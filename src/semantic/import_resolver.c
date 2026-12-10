#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "generic_forms.h"
#include "overloads.h"
#include "import_resolver.h"
#include "symbol_table.h"
#include <stdint.h>
#include "codegen/binary_emitter.h"
#include "compiler/compiler_context.h"
#include "lexer/lexer.h"
#include "parser/parser.h"
#include "string_intern.h"
#include "common.h"
#include "runtime/owned.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int is_absolute_path(const char *path) {
  if (!path || path[0] == '\0') {
    return 0;
  }
#ifdef _WIN32
  if (isalpha((unsigned char)path[0]) && path[1] == ':' &&
      (path[2] == '\\' || path[2] == '/')) {
    return 1;
  }
  if (path[0] == '\\' || path[0] == '/') {
    return 1;
  }
  return 0;
#else
  return path[0] == '/';
#endif
}

static char *canonicalize_path(const char *path) {
  if (!path) {
    return NULL;
  }
  char *full = mettle_realpath(path, NULL);
  if (full) {
    return full;
  }
  return strdup(path);
}

static int path_has_extension(const char *path) {
  if (!path) {
    return 0;
  }

  const char *last_slash = strrchr(path, '/');
  const char *last_backslash = strrchr(path, '\\');
  const char *last_sep =
      (last_slash > last_backslash) ? last_slash : last_backslash;
  const char *last_dot = strrchr(path, '.');

  return last_dot && (!last_sep || last_dot > last_sep);
}

static char *directory_from_file_path(const char *file_path) {
  if (!file_path) {
    return strdup(".");
  }

  const char *last_slash = strrchr(file_path, '/');
  const char *last_backslash = strrchr(file_path, '\\');
  const char *last_sep =
      (last_slash > last_backslash) ? last_slash : last_backslash;

  if (!last_sep) {
    return strdup(".");
  }

  size_t len = (size_t)(last_sep - file_path + 1);
  char *dir = malloc(len + 1);
  if (!dir) {
    return NULL;
  }

  memcpy(dir, file_path, len);
  dir[len] = '\0';
  return dir;
}

static char *join_paths(const char *left, const char *right) {
  if (!right) {
    return NULL;
  }
  if (!left || left[0] == '\0') {
    return strdup(right);
  }

  size_t left_len = strlen(left);
  size_t right_len = strlen(right);
  int has_sep = (left_len > 0 &&
                 (left[left_len - 1] == '/' || left[left_len - 1] == '\\'));

  char *joined = malloc(left_len + right_len + (has_sep ? 1 : 2));
  if (!joined) {
    return NULL;
  }

  memcpy(joined, left, left_len);
  if (!has_sep) {
#ifdef _WIN32
    joined[left_len++] = '\\';
#else
    joined[left_len++] = '/';
#endif
  }
  memcpy(joined + left_len, right, right_len);
  joined[left_len + right_len] = '\0';

  return joined;
}

static int file_exists_readable(const char *path) {
  if (!path) {
    return 0;
  }

  if (mettle_path_is_directory(path)) {
    return 0;
  }

  FILE *file = fopen(path, "r");
  if (!file) {
    return 0;
  }

  fclose(file);
  return 1;
}

static char *resolve_candidate_path(const char *candidate_base) {
  if (!candidate_base || candidate_base[0] == '\0') {
    return NULL;
  }

  if (file_exists_readable(candidate_base)) {
    return canonicalize_path(candidate_base);
  }

  size_t base_length = strlen(candidate_base);
  if (!path_has_extension(candidate_base) ||
      base_length < 7 ||
      strcmp(candidate_base + base_length - 7, ".mettle") != 0) {
    size_t len = base_length;
    char *with_ext = malloc(len + 8);
    if (!with_ext) {
      return NULL;
    }
    memcpy(with_ext, candidate_base, len);
    memcpy(with_ext + len, ".mettle", 8);

    if (file_exists_readable(with_ext)) {
      char *resolved = canonicalize_path(with_ext);
      free(with_ext);
      return resolved;
    }

    free(with_ext);
  }

  return NULL;
}

static char *resolve_suffixed_candidate(const char *base, const char *name) {
  size_t base_len = strlen(base);
  size_t name_len = strlen(name);
  char *path = malloc(base_len + name_len + 9);
  char *resolved = NULL;
  size_t i;
  if (!path) {
    return NULL;
  }
  memcpy(path, base, base_len);
  path[base_len] = '.';
  memcpy(path + base_len + 1, name, name_len);
  memcpy(path + base_len + 1 + name_len, ".mettle", 8);
  for (i = base_len + 1; i < base_len + 1 + name_len; i++) {
    if (path[i] == '-') {
      path[i] = '_';
    }
  }
  if (file_exists_readable(path)) {
    resolved = canonicalize_path(path);
  }
  free(path);
  return resolved;
}

static char *resolve_board_candidate(const ImportResolverOptions *options,
                                     const char *candidate_base) {
  const char *names[3];
  size_t count = 0;
  size_t i;
  if (options && options->target_is_bare && options->board &&
      candidate_base && candidate_base[0] &&
      !path_has_extension(candidate_base)) {
    names[count++] = options->board;
    if (options->board_chip && options->board_chip[0]) {
      names[count++] = options->board_chip;
    }
    names[count++] = "bare";
  }
  for (i = 0; i < count; i++) {
    char *resolved = resolve_suffixed_candidate(candidate_base, names[i]);
    if (resolved) {
      return resolved;
    }
  }
  return resolve_candidate_path(candidate_base);
}

static int import_uses_std_namespace(const char *import_path) {
  if (!import_path) {
    return 0;
  }
  return strncmp(import_path, "std/", 4) == 0 ||
         strncmp(import_path, "std\\", 4) == 0;
}

static void trim_trailing_separators(char *path) {
  size_t len = 0;
  if (!path) {
    return;
  }

  len = strlen(path);
  while (len > 0 && (path[len - 1] == '/' || path[len - 1] == '\\')) {
#ifdef _WIN32
    if (len == 3 && isalpha((unsigned char)path[0]) && path[1] == ':') {
      break;
    }
#endif
    if (len == 1) {
      break;
    }
    path[--len] = '\0';
  }
}

static int path_remove_last_component(char *path) {
  char *last_sep = NULL;

  if (!path || path[0] == '\0') {
    return 0;
  }

  trim_trailing_separators(path);
  last_sep = strrchr(path, '/');
  if (!last_sep || strrchr(path, '\\') > last_sep) {
    last_sep = strrchr(path, '\\');
  }
  if (!last_sep) {
    return 0;
  }

#ifdef _WIN32
  if (last_sep == path + 2 && isalpha((unsigned char)path[0]) &&
      path[1] == ':') {
    return 0;
  }
#endif
  if (last_sep == path) {
    return 0;
  }

  *last_sep = '\0';
  return 1;
}

static char *trim_whitespace_in_place(char *text) {
  char *end = NULL;
  if (!text) {
    return NULL;
  }
  while (*text && isspace((unsigned char)*text)) {
    text++;
  }
  end = text + strlen(text);
  while (end > text && isspace((unsigned char)end[-1])) {
    *--end = '\0';
  }
  return text;
}

typedef struct {
  char *deps_path;
  char *deps_dir;
} DepsFileLocation;

typedef struct {
  char *start_dir;
  DepsFileLocation *locations;
  size_t location_count;
} DepsWalkCacheEntry;

static DepsWalkCacheEntry *g_deps_walk_cache = NULL;
static size_t g_deps_walk_cache_count = 0;
static size_t g_deps_walk_cache_capacity = 0;

static void deps_walk_cache_reset(void) {
  for (size_t i = 0; i < g_deps_walk_cache_count; i++) {
    free(g_deps_walk_cache[i].start_dir);
    for (size_t j = 0; j < g_deps_walk_cache[i].location_count; j++) {
      free(g_deps_walk_cache[i].locations[j].deps_path);
      free(g_deps_walk_cache[i].locations[j].deps_dir);
    }
    free(g_deps_walk_cache[i].locations);
  }
  free(g_deps_walk_cache);
  g_deps_walk_cache = NULL;
  g_deps_walk_cache_count = 0;
  g_deps_walk_cache_capacity = 0;
}

static const DepsFileLocation *
deps_walk_lookup(const char *start_dir, size_t *out_count) {
  *out_count = 0;
  if (!start_dir || start_dir[0] == '\0') {
    return NULL;
  }

  for (size_t i = 0; i < g_deps_walk_cache_count; i++) {
    if (strcmp(g_deps_walk_cache[i].start_dir, start_dir) == 0) {
      *out_count = g_deps_walk_cache[i].location_count;
      return g_deps_walk_cache[i].locations;
    }
  }

  DepsFileLocation *locations = NULL;
  size_t location_count = 0;
  size_t location_capacity = 0;

  char *walk_dir = strdup(start_dir);
  while (walk_dir && walk_dir[0] != '\0') {
    char *deps_path = join_paths(walk_dir, "mettle.deps");
    if (deps_path && file_exists_readable(deps_path)) {
      if (location_count >= location_capacity) {
        size_t nc = location_capacity == 0 ? 4 : location_capacity * 2;
        DepsFileLocation *grown =
            realloc(locations, nc * sizeof(DepsFileLocation));
        if (grown) {
          locations = grown;
          location_capacity = nc;
        }
      }
      if (location_count < location_capacity) {
        locations[location_count].deps_path = deps_path;
        locations[location_count].deps_dir = strdup(walk_dir);
        location_count++;
        deps_path = NULL;
      }
    }
    free(deps_path);
    if (!path_remove_last_component(walk_dir)) {
      break;
    }
  }
  free(walk_dir);

  if (g_deps_walk_cache_count >= g_deps_walk_cache_capacity) {
    size_t nc =
        g_deps_walk_cache_capacity == 0 ? 16 : g_deps_walk_cache_capacity * 2;
    DepsWalkCacheEntry *grown =
        realloc(g_deps_walk_cache, nc * sizeof(DepsWalkCacheEntry));
    if (grown) {
      g_deps_walk_cache = grown;
      g_deps_walk_cache_capacity = nc;
    }
  }
  if (g_deps_walk_cache_count < g_deps_walk_cache_capacity) {
    g_deps_walk_cache[g_deps_walk_cache_count].start_dir = strdup(start_dir);
    g_deps_walk_cache[g_deps_walk_cache_count].locations = locations;
    g_deps_walk_cache[g_deps_walk_cache_count].location_count = location_count;
    g_deps_walk_cache_count++;
    *out_count = location_count;
    return g_deps_walk_cache[g_deps_walk_cache_count - 1].locations;
  }

  for (size_t j = 0; j < location_count; j++) {
    free(locations[j].deps_path);
    free(locations[j].deps_dir);
  }
  free(locations);
  return NULL;
}

static char *resolve_dependency_import(const ImportResolverOptions *options,
                                       const char *current_file_path,
                                       const char *import_path,
                                       int want_main_module) {
  char *search_dir = NULL;
  char *result = NULL;
  size_t package_name_len = 0;
  const char *package_rest = NULL;

  if (!current_file_path || !import_path || import_path[0] == '\0') {
    return NULL;
  }

  package_rest = strpbrk(import_path, "/\\");
  package_name_len =
      package_rest ? (size_t)(package_rest - import_path) : strlen(import_path);
  if (package_name_len == 0 || (want_main_module && package_rest)) {
    return NULL;
  }
  if (package_rest) {
    package_rest++;
  }

  search_dir = canonicalize_path(current_file_path);
  if (!search_dir) {
    search_dir = directory_from_file_path(current_file_path);
  } else {
    if (!path_remove_last_component(search_dir)) {
      free(search_dir);
      search_dir = directory_from_file_path(current_file_path);
    }
  }
  if (!search_dir) {
    return NULL;
  }

  size_t deps_loc_count = 0;
  const DepsFileLocation *deps_locs =
      deps_walk_lookup(search_dir, &deps_loc_count);

  for (size_t li = 0; li < deps_loc_count; li++) {
    const char *deps_path = deps_locs[li].deps_path;
    const char *deps_dir = deps_locs[li].deps_dir;
    {
      FILE *deps_file = fopen(deps_path, "r");
      if (deps_file) {
        char line[2048];
        while (fgets(line, sizeof(line), deps_file)) {
          char *separator = NULL;
          char *name = NULL;
          char *value = NULL;
          char *dep_root = NULL;
          char *candidate_base = NULL;

          name = trim_whitespace_in_place(line);
          if (!name[0] || name[0] == '#') {
            continue;
          }

          separator = strchr(name, '=');
          if (!separator) {
            continue;
          }

          *separator = '\0';
          value = trim_whitespace_in_place(separator + 1);
          name = trim_whitespace_in_place(name);
          if (!name[0] || !value[0]) {
            continue;
          }

          if (strlen(name) != package_name_len ||
              strncmp(name, import_path, package_name_len) != 0) {
            continue;
          }

          dep_root = is_absolute_path(value) ? strdup(value)
                                             : join_paths(deps_dir, value);
          if (!dep_root) {
            continue;
          }

          if (package_rest && package_rest[0] != '\0') {
            candidate_base = join_paths(dep_root, package_rest);
            free(dep_root);
          } else {
            candidate_base = dep_root;
          }

          if (want_main_module) {
            char *main_module = join_paths(candidate_base, name);
            result = resolve_board_candidate(options, main_module);
            free(main_module);
          } else {
            result = resolve_board_candidate(options, candidate_base);
          }
          free(candidate_base);
          if (result) {
            fclose(deps_file);
            free(search_dir);
            return result;
          }
        }
        fclose(deps_file);
      }
    }
  }
  free(search_dir);
  return NULL;
}

static int package_name_seen(char **seen, size_t count, const char *name) {
  size_t i;
  for (i = 0; i < count; i++) {
    if (strcmp(seen[i], name) == 0) {
      return 1;
    }
  }
  return 0;
}

static void visit_deps_file(const DepsFileLocation *location, char ***seen,
                            size_t *seen_count, ImportPackageVisitor visit,
                            void *data) {
  FILE *deps_file = fopen(location->deps_path, "r");
  char line[2048];
  while (deps_file && fgets(line, sizeof(line), deps_file)) {
    char *name = trim_whitespace_in_place(line);
    char *separator = strchr(name, '=');
    char *value;
    char *root;
    char **grown;
    if (name[0] == '#' || !separator) {
      continue;
    }
    *separator = '\0';
    value = trim_whitespace_in_place(separator + 1);
    name = trim_whitespace_in_place(name);
    if (!name[0] || !value[0] || package_name_seen(*seen, *seen_count, name)) {
      continue;
    }
    grown = realloc(*seen, (*seen_count + 1) * sizeof(char *));
    if (!grown) {
      break;
    }
    *seen = grown;
    (*seen)[(*seen_count)++] = strdup(name);
    root = is_absolute_path(value) ? strdup(value)
                                   : join_paths(location->deps_dir, value);
    if (root) {
      visit(name, root, data);
      free(root);
    }
  }
  if (deps_file) {
    fclose(deps_file);
  }
}

void import_resolver_each_package(const char *file_path,
                                  ImportPackageVisitor visit, void *data) {
  char *search_dir = file_path ? canonicalize_path(file_path) : NULL;
  const DepsFileLocation *locations;
  char **seen = NULL;
  size_t seen_count = 0;
  size_t count = 0;
  size_t i;
  if (!search_dir || !path_remove_last_component(search_dir)) {
    free(search_dir);
    search_dir = file_path ? directory_from_file_path(file_path) : NULL;
  }
  if (!search_dir) {
    return;
  }
  locations = deps_walk_lookup(search_dir, &count);
  for (i = 0; i < count; i++) {
    visit_deps_file(&locations[i], &seen, &seen_count, visit, data);
  }
  for (i = 0; i < seen_count; i++) {
    free(seen[i]);
  }
  free(seen);
  free(search_dir);
}

typedef struct {
  char *old_name;
  char *new_name;
} NameRewrite;

typedef struct {
  char **resolved_files;
  size_t resolved_count;
  size_t resolved_capacity;
  char **active_files;
  size_t active_count;
  size_t active_capacity;
  char **import_chain;
  size_t chain_depth;
  size_t chain_capacity;
  ErrorReporter *reporter;
  const ImportResolverOptions *options;
  NameRewrite *carried_rewrites;
  size_t carried_rewrite_count;
} ImportContext;


typedef struct {
  char *alias;
  const char *prefix;
  char **members;
  const char **owners;
  const char **variants;
  size_t member_count;
  size_t member_capacity;
} NamespaceBinding;

typedef struct RewriteScope {
  char **names;
  size_t count;
  size_t capacity;
  struct RewriteScope *parent;
} RewriteScope;

static const char *get_declaration_name(ASTNode *decl);
static int is_declaration_exported(ASTNode *decl);

static int replace_interned_string(char **slot, const char *value) {
  char *replacement = NULL;

  if (!slot) {
    return 0;
  }

  if (value) {
    replacement = (char *)string_intern(value);
    if (!replacement) {
      return 0;
    }
  }

  mettle_free_string(*slot);
  *slot = replacement;
  return 1;
}

static int append_string(char ***items, size_t *count, size_t *capacity,
                         const char *value) {
  if (!items || !count || !capacity || !value) {
    return 0;
  }

  if (*count >= *capacity) {
    size_t new_capacity = *capacity == 0 ? 8 : (*capacity * 2);
    char **grown = realloc(*items, new_capacity * sizeof(char *));
    if (!grown) {
      return 0;
    }
    *items = grown;
    *capacity = new_capacity;
  }

  (*items)[*count] = strdup(value);
  if (!(*items)[*count]) {
    return 0;
  }

  (*count)++;
  return 1;
}

static char *duplicate_string_slice(const char *value, size_t length) {
  char *copy = NULL;

  if (!value) {
    return NULL;
  }

  copy = malloc(length + 1);
  if (!copy) {
    return NULL;
  }

  memcpy(copy, value, length);
  copy[length] = '\0';
  return copy;
}

static void free_string_array(char **items, size_t count) {
  mettle_free_string_array(items, count);
}

static int clone_string_array(char **items, size_t count, char ***out_items,
                              size_t *out_count, size_t *out_capacity) {
  *out_items = NULL;
  *out_count = 0;
  *out_capacity = 0;

  for (size_t i = 0; i < count; i++) {
    if (!append_string(out_items, out_count, out_capacity, items[i])) {
      free_string_array(*out_items, *out_count);
      *out_items = NULL;
      *out_count = 0;
      *out_capacity = 0;
      return 0;
    }
  }

  return 1;
}

static int import_context_init_child(ImportContext *child,
                                     const ImportContext *parent) {
  if (!child || !parent) {
    return 0;
  }

  memset(child, 0, sizeof(*child));
  child->reporter = parent->reporter;
  child->options = parent->options;

  if (!clone_string_array(parent->active_files, parent->active_count,
                          &child->active_files, &child->active_count,
                          &child->active_capacity)) {
    return 0;
  }

  if (!clone_string_array(parent->import_chain, parent->chain_depth,
                          &child->import_chain, &child->chain_depth,
                          &child->chain_capacity)) {
    free_string_array(child->active_files, child->active_count);
    memset(child, 0, sizeof(*child));
    child->reporter = parent->reporter;
    child->options = parent->options;
    return 0;
  }
  return 1;
}

static void free_name_rewrites(NameRewrite *rewrites, size_t rewrite_count);

static void import_context_destroy(ImportContext *ctx) {
  if (!ctx) {
    return;
  }

  free_string_array(ctx->resolved_files, ctx->resolved_count);
  free_string_array(ctx->active_files, ctx->active_count);
  free_string_array(ctx->import_chain, ctx->chain_depth);
  free_name_rewrites(ctx->carried_rewrites, ctx->carried_rewrite_count);
  memset(ctx, 0, sizeof(*ctx));
}

static struct {
  const NameRewrite *rewrites;
  size_t count;
  size_t *slots;
  size_t slot_count;
} g_rewrite_index;

static size_t rewrite_name_hash(const char *name, size_t length) {
  size_t hash = 1469598103934665603ull;
  for (size_t i = 0; i < length; i++) {
    hash = (hash ^ (unsigned char)name[i]) * 1099511628211ull;
  }
  return hash ^ (hash >> 29);
}

static void forget_rewrite_index(void) {
  free(g_rewrite_index.slots);
  memset(&g_rewrite_index, 0, sizeof(g_rewrite_index));
}

static void index_rewrites(const NameRewrite *rewrites, size_t count) {
  size_t slots = 32;
  forget_rewrite_index();
  while (slots < count * 2) {
    slots *= 2;
  }
  g_rewrite_index.slots = count > 8 ? calloc(slots, sizeof(size_t)) : NULL;
  if (!g_rewrite_index.slots) {
    return;
  }
  g_rewrite_index.rewrites = rewrites;
  g_rewrite_index.count = count;
  g_rewrite_index.slot_count = slots;
  for (size_t i = 0; i < count; i++) {
    const char *name = rewrites[i].old_name;
    size_t at = rewrite_name_hash(name, strlen(name)) & (slots - 1);
    while (g_rewrite_index.slots[at] &&
           strcmp(rewrites[g_rewrite_index.slots[at] - 1].old_name, name) !=
               0) {
      at = (at + 1) & (slots - 1);
    }
    if (!g_rewrite_index.slots[at]) {
      g_rewrite_index.slots[at] = i + 1;
    }
  }
}

static int rewrite_is_named(const NameRewrite *rewrite, const char *name,
                            size_t length) {
  return strncmp(rewrite->old_name, name, length) == 0 &&
         rewrite->old_name[length] == '\0';
}

static size_t find_rewrite_at(const NameRewrite *rewrites, size_t count,
                              const char *name, size_t length) {
  size_t at;
  if (!rewrites || !name) {
    return SIZE_MAX;
  }
  if (g_rewrite_index.rewrites != rewrites || g_rewrite_index.count != count) {
    for (size_t i = 0; i < count; i++) {
      if (rewrite_is_named(&rewrites[i], name, length)) {
        return i;
      }
    }
    return SIZE_MAX;
  }
  at = rewrite_name_hash(name, length) & (g_rewrite_index.slot_count - 1);
  while (g_rewrite_index.slots[at]) {
    size_t found = g_rewrite_index.slots[at] - 1;
    if (rewrite_is_named(&rewrites[found], name, length)) {
      return found;
    }
    at = (at + 1) & (g_rewrite_index.slot_count - 1);
  }
  return SIZE_MAX;
}

static const char *find_name_rewrite(const NameRewrite *rewrites,
                                     size_t rewrite_count,
                                     const char *name) {
  size_t at = name ? find_rewrite_at(rewrites, rewrite_count, name,
                                     strlen(name))
                   : SIZE_MAX;
  return at == SIZE_MAX ? NULL : rewrites[at].new_name;
}

static const char *find_name_rewrite_slice(const NameRewrite *rewrites,
                                           size_t rewrite_count,
                                           const char *name,
                                           size_t name_len) {
  size_t at = find_rewrite_at(rewrites, rewrite_count, name, name_len);
  return at == SIZE_MAX ? NULL : rewrites[at].new_name;
}

static int add_name_rewrite(NameRewrite **rewrites, size_t *rewrite_count,
                            size_t *rewrite_capacity, const char *old_name,
                            const char *new_name) {
  if (!rewrites || !rewrite_count || !rewrite_capacity || !old_name ||
      !new_name) {
    return 0;
  }

  for (size_t i = 0; i < *rewrite_count; i++) {
    if (strcmp((*rewrites)[i].old_name, old_name) == 0) {
      return 1;
    }
  }

  if (*rewrite_count >= *rewrite_capacity) {
    size_t new_capacity = *rewrite_capacity == 0 ? 8 : (*rewrite_capacity * 2);
    NameRewrite *grown = realloc(*rewrites, new_capacity * sizeof(NameRewrite));
    if (!grown) {
      return 0;
    }
    *rewrites = grown;
    *rewrite_capacity = new_capacity;
  }

  (*rewrites)[*rewrite_count].old_name = strdup(old_name);
  if (!(*rewrites)[*rewrite_count].old_name) {
    return 0;
  }

  (*rewrites)[*rewrite_count].new_name = strdup(new_name);
  if (!(*rewrites)[*rewrite_count].new_name) {
    free((*rewrites)[*rewrite_count].old_name);
    (*rewrites)[*rewrite_count].old_name = NULL;
    return 0;
  }

  (*rewrite_count)++;
  return 1;
}

static void free_name_rewrites(NameRewrite *rewrites, size_t rewrite_count) {
  if (!rewrites) {
    return;
  }
  for (size_t i = 0; i < rewrite_count; i++) {
    free(rewrites[i].old_name);
    free(rewrites[i].new_name);
  }
  free(rewrites);
}

static NamespaceBinding *find_namespace_binding(NamespaceBinding *bindings,
                                                size_t binding_count,
                                                const char *alias) {
  if (!bindings || !alias) {
    return NULL;
  }

  for (size_t i = 0; i < binding_count; i++) {
    if (strcmp(bindings[i].alias, alias) == 0) {
      return &bindings[i];
    }
  }

  return NULL;
}

static const NamespaceBinding *
find_namespace_binding_const(const NamespaceBinding *bindings,
                             size_t binding_count, const char *alias) {
  return find_namespace_binding((NamespaceBinding *)bindings, binding_count,
                                alias);
}

static int has_namespace_binding(const NamespaceBinding *bindings,
                                 size_t binding_count, const char *alias) {
  return find_namespace_binding_const(bindings, binding_count, alias) != NULL;
}

static int add_namespace_binding(NamespaceBinding **bindings,
                                 size_t *binding_count,
                                 size_t *binding_capacity,
                                 const char *alias) {
  if (!bindings || !binding_count || !binding_capacity || !alias) {
    return 0;
  }

  if (has_namespace_binding(*bindings, *binding_count, alias)) {
    return 1;
  }

  if (*binding_count >= *binding_capacity) {
    size_t new_capacity = *binding_capacity == 0 ? 4 : (*binding_capacity * 2);
    NamespaceBinding *grown =
        realloc(*bindings, new_capacity * sizeof(NamespaceBinding));
    if (!grown) {
      return 0;
    }
    *bindings = grown;
    *binding_capacity = new_capacity;
  }

  (*bindings)[*binding_count].alias = strdup(alias);
  if (!(*bindings)[*binding_count].alias) {
    return 0;
  }
  (*bindings)[*binding_count].prefix = NULL;
  (*bindings)[*binding_count].members = NULL;
  (*bindings)[*binding_count].owners = NULL;
  (*bindings)[*binding_count].variants = NULL;
  (*bindings)[*binding_count].member_count = 0;
  (*bindings)[*binding_count].member_capacity = 0;

  (*binding_count)++;
  return 1;
}

static int namespace_binding_allows_member(const NamespaceBinding *bindings,
                                           size_t binding_count,
                                           const char *alias,
                                           const char *member) {
  const NamespaceBinding *binding =
      find_namespace_binding_const(bindings, binding_count, alias);
  if (!binding || !member) {
    return 0;
  }

  for (size_t i = 0; i < binding->member_count; i++) {
    if (strcmp(binding->members[i], member) == 0) {
      return 1;
    }
  }

  return 0;
}

static int add_namespace_binding_member(NamespaceBinding **bindings,
                                        size_t *binding_count,
                                        size_t *binding_capacity,
                                        const char *alias, const char *member,
                                        const char *owner,
                                        const char *variant) {
  if (!bindings || !binding_count || !binding_capacity || !alias || !member) {
    return 0;
  }

  if (!add_namespace_binding(bindings, binding_count, binding_capacity,
                             alias)) {
    return 0;
  }

  NamespaceBinding *binding =
      find_namespace_binding(*bindings, *binding_count, alias);
  if (!binding) {
    return 0;
  }

  for (size_t i = 0; i < binding->member_count; i++) {
    if (strcmp(binding->members[i], member) == 0) {
      return 1;
    }
  }

  if (binding->member_count >= binding->member_capacity) {
    size_t new_capacity =
        binding->member_capacity == 0 ? 8 : binding->member_capacity * 2;
    char **grown =
        realloc(binding->members, new_capacity * sizeof(char *));
    const char **owners;
    const char **variants;
    if (!grown) {
      return 0;
    }
    binding->members = grown;
    owners = realloc((void *)binding->owners, new_capacity * sizeof(char *));
    if (!owners) {
      return 0;
    }
    binding->owners = owners;
    variants =
        realloc((void *)binding->variants, new_capacity * sizeof(char *));
    if (!variants) {
      return 0;
    }
    binding->variants = variants;
    binding->member_capacity = new_capacity;
  }

  binding->owners[binding->member_count] =
      owner ? string_intern(owner) : NULL;
  binding->variants[binding->member_count] =
      variant ? string_intern(variant) : NULL;
  binding->members[binding->member_count] = strdup(member);
  if (!binding->members[binding->member_count]) {
    return 0;
  }
  binding->member_count++;
  return 1;
}

static void free_namespace_bindings(NamespaceBinding *bindings,
                                    size_t binding_count) {
  if (!bindings) {
    return;
  }
  for (size_t i = 0; i < binding_count; i++) {
    free(bindings[i].alias);
    free_string_array(bindings[i].members, bindings[i].member_count);
    free((void *)bindings[i].owners);
    free((void *)bindings[i].variants);
  }
  free(bindings);
}

static int scope_contains_current(const RewriteScope *scope, const char *name) {
  if (!scope || !name) {
    return 0;
  }

  for (size_t i = 0; i < scope->count; i++) {
    if (strcmp(scope->names[i], name) == 0) {
      return 1;
    }
  }

  return 0;
}

static int scope_contains(const RewriteScope *scope, const char *name) {
  const RewriteScope *current = scope;
  while (current) {
    if (scope_contains_current(current, name)) {
      return 1;
    }
    current = current->parent;
  }
  return 0;
}

static int scope_add_name(RewriteScope *scope, const char *name) {
  if (!scope || !name) {
    return 1;
  }

  if (scope_contains_current(scope, name)) {
    return 1;
  }

  return append_string(&scope->names, &scope->count, &scope->capacity, name);
}

static void scope_cleanup(RewriteScope *scope) {
  if (!scope) {
    return;
  }
  free_string_array(scope->names, scope->count);
  scope->names = NULL;
  scope->count = 0;
  scope->capacity = 0;
  scope->parent = NULL;
}

static int is_identifier_start_char(char ch) {
  return isalpha((unsigned char)ch) || ch == '_';
}

static int is_identifier_char(char ch) {
  return isalnum((unsigned char)ch) || ch == '_';
}

static int append_text_fragment(char **buffer, size_t *length, size_t *capacity,
                                const char *text, size_t text_len) {
  if (!buffer || !length || !capacity || (!text && text_len > 0)) {
    return 0;
  }

  if (*length + text_len + 1 > *capacity) {
    size_t new_capacity = *capacity == 0 ? 64 : *capacity;
    while (*length + text_len + 1 > new_capacity) {
      new_capacity *= 2;
    }
    char *grown = realloc(*buffer, new_capacity);
    if (!grown) {
      return 0;
    }
    *buffer = grown;
    *capacity = new_capacity;
  }

  if (text_len > 0) {
    memcpy(*buffer + *length, text, text_len);
    *length += text_len;
  }
  (*buffer)[*length] = '\0';
  return 1;
}

static char *build_qualified_name(const char *alias, const char *name) {
  size_t alias_len = 0;
  size_t name_len = 0;
  char *qualified = NULL;

  if (!alias || !name) {
    return NULL;
  }

  alias_len = strlen(alias);
  name_len = strlen(name);
  qualified = malloc(alias_len + name_len + 3);
  if (!qualified) {
    return NULL;
  }

  snprintf(qualified, alias_len + name_len + 3, "%s__%s", alias, name);
  return qualified;
}

static unsigned char *g_capture_probe = NULL;

static int probe_capture(const char *name, const NameRewrite *rewrites,
                         size_t rewrite_count, const RewriteScope *scope) {
  size_t at;
  if (!g_capture_probe) {
    return 0;
  }
  at = find_rewrite_at(rewrites, rewrite_count, name, strlen(name));
  if (at != SIZE_MAX) {
    g_capture_probe[at] |=
        (unsigned char)scope_contains(scope, rewrites[at].new_name);
  }
  return 1;
}

static int rename_string_if_needed(char **slot, const NameRewrite *rewrites,
                                   size_t rewrite_count) {
  const char *replacement = NULL;

  if (!slot || !*slot || g_capture_probe) {
    return 1;
  }

  replacement = find_name_rewrite(rewrites, rewrite_count, *slot);
  if (!replacement) {
    return 1;
  }

  return replace_interned_string(slot, replacement);
}

static size_t dotted_name_length(const char *text) {
  size_t length = 0;
  for (;;) {
    while (is_identifier_char(text[length])) {
      length++;
    }
    if (text[length] != '.' || !is_identifier_start_char(text[length + 1])) {
      return length;
    }
    length++;
  }
}

static char *join_dotted_name(const char *text, size_t length) {
  char *joined = malloc(length * 2 + 1);
  size_t used = 0;
  for (size_t i = 0; joined && i < length; i++) {
    if (text[i] == '.') {
      joined[used++] = '_';
      joined[used++] = '_';
    } else {
      joined[used++] = text[i];
    }
  }
  if (joined) {
    joined[used] = '\0';
  }
  return joined;
}

typedef struct {
  const char *owner;
  const char *variant;
} VariantPath;

static void find_variant_path(const NamespaceBinding *binding,
                              const char *member, VariantPath *out) {
  for (size_t i = 0; out && binding->owners && i < binding->member_count;
       i++) {
    if (binding->owners[i] && strcmp(binding->members[i], member) == 0) {
      char *owner = build_qualified_name(
          binding->prefix ? binding->prefix : binding->alias,
          binding->owners[i]);
      out->owner = owner ? string_intern(owner) : NULL;
      out->variant = binding->variants[i];
      free(owner);
      return;
    }
  }
}

static char *resolve_dotted_name_variant(const char *text,
                                         const NamespaceBinding *bindings,
                                         size_t binding_count,
                                         size_t *consumed,
                                         VariantPath *variant);

static char *resolve_dotted_name(const char *text,
                                 const NamespaceBinding *bindings,
                                 size_t binding_count, size_t *consumed) {
  return resolve_dotted_name_variant(text, bindings, binding_count, consumed,
                                     NULL);
}

static char *resolve_dotted_name_variant(const char *text,
                                         const NamespaceBinding *bindings,
                                         size_t binding_count,
                                         size_t *consumed,
                                         VariantPath *variant) {
  size_t length = dotted_name_length(text);
  const char *first_dot = memchr(text, '.', length);
  char *alias = NULL;
  char *found = NULL;
  if (!first_dot) {
    return NULL;
  }
  alias = duplicate_string_slice(text, (size_t)(first_dot - text));
  while (alias && !found && text + length > first_dot) {
    char *member = join_dotted_name(
        first_dot + 1, length - (size_t)(first_dot + 1 - text));
    if (member && namespace_binding_allows_member(bindings, binding_count,
                                                  alias, member)) {
      const NamespaceBinding *binding =
          find_namespace_binding_const(bindings, binding_count, alias);
      found = build_qualified_name(binding->prefix ? binding->prefix : alias,
                                   member);
      find_variant_path(binding, member, variant);
      *consumed = length;
    }
    free(member);
    while (length > 0 && text[length - 1] != '.') {
      length--;
    }
    if (length > 0) {
      length--;
    }
  }
  free(alias);
  return found;
}

static char *rewrite_type_string(const char *type_name,
                                 const NameRewrite *rewrites,
                                 size_t rewrite_count,
                                 const NamespaceBinding *bindings,
                                 size_t binding_count) {
  char *rewritten = NULL;
  size_t length = 0;
  size_t capacity = 0;
  size_t i = 0;

  if (!type_name) {
    return NULL;
  }

  while (type_name[i] != '\0') {
    if (is_identifier_start_char(type_name[i])) {
      size_t ident_start = i;
      size_t ident_len = 1;
      const char *replacement = NULL;

      while (is_identifier_char(type_name[i + ident_len])) {
        ident_len++;
      }

      if (binding_count > 0 && type_name[ident_start + ident_len] == '.' &&
          is_identifier_start_char(type_name[ident_start + ident_len + 1]) &&
          (ident_start == 0 || type_name[ident_start - 1] != '.')) {
        size_t consumed = 0;
        char *qualified = resolve_dotted_name(type_name + ident_start, bindings,
                                              binding_count, &consumed);
        if (qualified) {
          int appended = append_text_fragment(&rewritten, &length, &capacity,
                                              qualified, strlen(qualified));
          free(qualified);
          if (!appended) {
            free(rewritten);
            return NULL;
          }
          i = ident_start + consumed;
          continue;
        }
      }

      if (ident_start == 0 || type_name[ident_start - 1] != '.') {
        replacement = find_name_rewrite_slice(
            rewrites, rewrite_count, type_name + ident_start, ident_len);
      }
      if (replacement) {
        if (!append_text_fragment(&rewritten, &length, &capacity, replacement,
                                  strlen(replacement))) {
          free(rewritten);
          return NULL;
        }
      } else if (!append_text_fragment(&rewritten, &length, &capacity,
                                       type_name + ident_start, ident_len)) {
        free(rewritten);
        return NULL;
      }

      i = ident_start + ident_len;
      continue;
    }

    if (!append_text_fragment(&rewritten, &length, &capacity, &type_name[i],
                              1)) {
      free(rewritten);
      return NULL;
    }
    i++;
  }

  if (!rewritten) {
    rewritten = strdup(type_name);
  }

  return rewritten;
}

static char *rewrite_assembly_text(const char *assembly,
                                   const NameRewrite *rewrites,
                                   size_t rewrite_count,
                                   const RewriteScope *scope) {
  char *rewritten = NULL;
  size_t length = 0;
  size_t capacity = 0;
  size_t i = 0;

  if (!assembly) {
    return NULL;
  }

  while (assembly[i] != '\0') {
    if (assembly[i] == '"' || assembly[i] == '\'') {
      char quote = assembly[i];
      size_t start = i++;
      while (assembly[i] != '\0' && assembly[i] != quote) {
        if (assembly[i] == '\\' && assembly[i + 1] != '\0') {
          i++;
        }
        i++;
      }
      if (assembly[i] != '\0') {
        i++;
      }
      if (!append_text_fragment(&rewritten, &length, &capacity,
                                assembly + start, i - start)) {
        free(rewritten);
        return NULL;
      }
      continue;
    }

    if (is_identifier_start_char(assembly[i])) {
      size_t start = i;
      size_t ident_len = 1;
      const char *replacement = NULL;
      char *token = NULL;

      while (is_identifier_char(assembly[start + ident_len])) {
        ident_len++;
      }

      token = duplicate_string_slice(assembly + start, ident_len);
      if (!token) {
        free(rewritten);
        return NULL;
      }
      if (!scope_contains(scope, token)) {
        replacement = find_name_rewrite_slice(rewrites, rewrite_count,
                                              assembly + start, ident_len);
      }
      free(token);

      if (!append_text_fragment(&rewritten, &length, &capacity,
                                replacement ? replacement : assembly + start,
                                replacement ? strlen(replacement)
                                            : ident_len)) {
        free(rewritten);
        return NULL;
      }

      i = start + ident_len;
      continue;
    }

    if (!append_text_fragment(&rewritten, &length, &capacity, &assembly[i],
                              1)) {
      free(rewritten);
      return NULL;
    }
    i++;
  }

  if (!rewritten) {
    rewritten = strdup(assembly);
  }

  return rewritten;
}

static ASTNode *import_str_path(const ASTNode *node) {
  const ImportStrExpression *embed = (const ImportStrExpression *)node->data;
  return embed ? embed->path : NULL;
}

static int rewrite_type_string_in_place(char **slot, const NameRewrite *rewrites,
                                        size_t rewrite_count,
                                        const NamespaceBinding *bindings,
                                        size_t binding_count) {
  char *rewritten = NULL;

  if (!slot || !*slot || g_capture_probe) {
    return 1;
  }

  rewritten = rewrite_type_string(*slot, rewrites, rewrite_count, bindings,
                                  binding_count);
  if (!rewritten) {
    return 0;
  }

  if (!replace_interned_string(slot, rewritten)) {
    free(rewritten);
    return 0;
  }

  free(rewritten);
  return 1;
}

static int rewrite_node_names(ASTNode *node, const NameRewrite *rewrites,
                              size_t rewrite_count,
                              const NamespaceBinding *bindings,
                              size_t binding_count, RewriteScope *scope,
                              int program_creates_scope);

static int rebuild_call_children(ASTNode *node) {
  CallExpression *call = NULL;

  if (!node || node->type != AST_FUNCTION_CALL || !node->data) {
    return 0;
  }

  call = (CallExpression *)node->data;
  free(node->children);
  node->children = NULL;
  node->child_count = 0;

  for (size_t i = 0; i < call->argument_count; i++) {
    ast_add_child(node, call->arguments[i]);
  }
  if (call->object) {
    ast_add_child(node, call->object);
  }

  return 1;
}

static int rewrite_program_names(ASTNode *program, const NameRewrite *rewrites,
                                 size_t rewrite_count,
                                 const NamespaceBinding *bindings,
                                 size_t binding_count, RewriteScope *scope,
                                 int create_scope) {
  Program *prog = NULL;
  RewriteScope block_scope;
  RewriteScope *active_scope = scope;

  if (!program || program->type != AST_PROGRAM) {
    return 1;
  }

  prog = (Program *)program->data;
  if (!prog) {
    return 1;
  }

  if (create_scope) {
    memset(&block_scope, 0, sizeof(block_scope));
    block_scope.parent = scope;
    active_scope = &block_scope;
  }

  for (size_t i = 0; i < prog->declaration_count; i++) {
    if (!rewrite_node_names(prog->declarations[i], rewrites, rewrite_count,
                            bindings, binding_count, active_scope, 1)) {
      if (create_scope) {
        scope_cleanup(&block_scope);
      }
      return 0;
    }
  }

  if (create_scope) {
    scope_cleanup(&block_scope);
  }

  return 1;
}

static int rename_program(ASTNode *program, const NameRewrite *rewrites,
                          size_t count) {
  int ok;
  index_rewrites(rewrites, count);
  ok = rewrite_program_names(program, rewrites, count, NULL, 0, NULL, 0);
  forget_rewrite_index();
  return ok;
}

static int rewrite_declaration_names(ASTNode *node,
                                     const NameRewrite *rewrites,
                                     size_t rewrite_count,
                                     const NamespaceBinding *bindings,
                                     size_t binding_count,
                                     RewriteScope *scope);
static int rewrite_function_declaration_names(ASTNode *node,
                                              const NameRewrite *rewrites,
                                              size_t rewrite_count,
                                              const NamespaceBinding *bindings,
                                              size_t binding_count,
                                              RewriteScope *scope);
static void collect_declaration_dependency_names(ASTNode *node, char ***names,
                                                 size_t *count,
                                                 size_t *capacity);

static int rewrite_arm_qualifier(MatchArm *arm, const NameRewrite *rewrites,
                                 size_t rewrite_count,
                                 const NamespaceBinding *bindings,
                                 size_t binding_count) {
  size_t length;
  size_t consumed = 0;
  char *path = NULL;
  char *reached = NULL;
  if (!arm->qualifier || !arm->variant_name) {
    return 1;
  }
  length = strlen(arm->qualifier) + strlen(arm->variant_name) + 2;
  path = binding_count > 0 ? malloc(length) : NULL;
  if (path) {
    VariantPath variant = {NULL, NULL};
    snprintf(path, length, "%s.%s", arm->qualifier, arm->variant_name);
    reached = resolve_dotted_name_variant(path, bindings, binding_count,
                                          &consumed, &variant);
    if (reached && path[consumed] == '\0') {
      free(path);
      free(reached);
      return replace_interned_string(&arm->qualifier, variant.owner);
    }
    free(path);
    free(reached);
  }
  return rewrite_type_string_in_place(&arm->qualifier, rewrites, rewrite_count,
                                      bindings, binding_count);
}

static int rewrite_branch_names(ASTNode *node, const NameRewrite *rewrites,
                              size_t rewrite_count,
                              const NamespaceBinding *bindings,
                              size_t binding_count, RewriteScope *scope) {
  if (!node) {
    return 1;
  }

  switch (node->type) {
  case AST_SWITCH_STATEMENT: {
    SwitchStatement *switch_stmt = (SwitchStatement *)node->data;
    if (!switch_stmt) {
      return 1;
    }
    if (switch_stmt->expression &&
        !rewrite_node_names(switch_stmt->expression, rewrites, rewrite_count,
                            bindings, binding_count, scope, 1)) {
      return 0;
    }
    for (size_t i = 0; i < switch_stmt->case_count; i++) {
      if (!rewrite_node_names(switch_stmt->cases[i], rewrites, rewrite_count,
                              bindings, binding_count, scope, 1)) {
        return 0;
      }
    }
    return 1;
  }

  case AST_CASE_CLAUSE: {
    CaseClause *case_clause = (CaseClause *)node->data;
    if (!case_clause) {
      return 1;
    }
    if (case_clause->value &&
        !rewrite_node_names(case_clause->value, rewrites, rewrite_count,
                            bindings, binding_count, scope, 1)) {
      return 0;
    }
    if (case_clause->body &&
        !rewrite_node_names(case_clause->body, rewrites, rewrite_count,
                            bindings, binding_count, scope, 1)) {
      return 0;
    }
    return 1;
  }

  case AST_MATCH_STATEMENT: {
    MatchStatement *match = (MatchStatement *)node->data;
    if (!match) {
      return 1;
    }

    if (match->expression &&
        !rewrite_node_names(match->expression, rewrites, rewrite_count,
                            bindings, binding_count, scope, 1)) {
      return 0;
    }

    for (size_t i = 0; i < match->arm_count; i++) {
      RewriteScope arm_scope;
      RewriteScope *body_scope = scope;

      if (!rewrite_arm_qualifier(&match->arms[i], rewrites, rewrite_count,
                                 bindings, binding_count)) {
        return 0;
      }

      if (match->arms[i].binding_name) {
        memset(&arm_scope, 0, sizeof(arm_scope));
        arm_scope.parent = scope;
        body_scope = &arm_scope;
        if (!scope_add_name(&arm_scope, match->arms[i].binding_name)) {
          scope_cleanup(&arm_scope);
          return 0;
        }
      }

      if (match->arms[i].body &&
          !rewrite_node_names(match->arms[i].body, rewrites, rewrite_count,
                              bindings, binding_count, body_scope, 1)) {
        if (body_scope == &arm_scope) {
          scope_cleanup(&arm_scope);
        }
        return 0;
      }

      if (body_scope == &arm_scope) {
        scope_cleanup(&arm_scope);
      }
    }

    return 1;
  }

  case AST_DEFER_STATEMENT:
  case AST_ERRDEFER_STATEMENT: {
    DeferStatement *defer_stmt = (DeferStatement *)node->data;
    if (!defer_stmt || !defer_stmt->statement) {
      return 1;
    }
    return rewrite_node_names(defer_stmt->statement, rewrites, rewrite_count,
                              bindings, binding_count, scope, 1);
  }

  case AST_VALUE_SCOPE: {
    ValueScope *value_scope = (ValueScope *)node->data;
    return !value_scope || !value_scope->body ||
           rewrite_node_names(value_scope->body, rewrites, rewrite_count,
                              bindings, binding_count, scope, 1);
  }

  case AST_YIELD_STATEMENT: {
    YieldStatement *yield = (YieldStatement *)node->data;
    return !yield || !yield->value ||
           rewrite_node_names(yield->value, rewrites, rewrite_count, bindings,
                              binding_count, scope, 1);
  }

  case AST_INLINE_ASM: {
    InlineAsm *asm_block = (InlineAsm *)node->data;
    char *rewritten = NULL;

    if (!asm_block || !asm_block->assembly_code || g_capture_probe) {
      return 1;
    }

    rewritten = rewrite_assembly_text(asm_block->assembly_code, rewrites,
                                      rewrite_count, scope);
    if (!rewritten) {
      return 0;
    }
    if (!replace_interned_string(&asm_block->assembly_code, rewritten)) {
      free(rewritten);
      return 0;
    }
    free(rewritten);
    return 1;
  }

  default:
    return 1;
  }
}

static int rewrite_statement_names(ASTNode *node, const NameRewrite *rewrites,
                              size_t rewrite_count,
                              const NamespaceBinding *bindings,
                              size_t binding_count, RewriteScope *scope) {
  if (!node) {
    return 1;
  }

  switch (node->type) {
  case AST_IF_STATEMENT: {
    IfStatement *if_stmt = (IfStatement *)node->data;
    if (!if_stmt) {
      return 1;
    }
    if (if_stmt->condition &&
        !rewrite_node_names(if_stmt->condition, rewrites, rewrite_count,
                            bindings, binding_count, scope, 1)) {
      return 0;
    }
    if (if_stmt->then_branch &&
        !rewrite_node_names(if_stmt->then_branch, rewrites, rewrite_count,
                            bindings, binding_count, scope, 1)) {
      return 0;
    }
    for (size_t i = 0; i < if_stmt->else_if_count; i++) {
      if (if_stmt->else_ifs[i].condition &&
          !rewrite_node_names(if_stmt->else_ifs[i].condition, rewrites,
                              rewrite_count, bindings, binding_count, scope,
                              1)) {
        return 0;
      }
      if (if_stmt->else_ifs[i].body &&
          !rewrite_node_names(if_stmt->else_ifs[i].body, rewrites,
                              rewrite_count, bindings, binding_count, scope,
                              1)) {
        return 0;
      }
    }
    if (if_stmt->else_branch &&
        !rewrite_node_names(if_stmt->else_branch, rewrites, rewrite_count,
                            bindings, binding_count, scope, 1)) {
      return 0;
    }
    return 1;
  }

  case AST_WHILE_STATEMENT: {
    WhileStatement *while_stmt = (WhileStatement *)node->data;
    if (!while_stmt) {
      return 1;
    }
    if (while_stmt->condition &&
        !rewrite_node_names(while_stmt->condition, rewrites, rewrite_count,
                            bindings, binding_count, scope, 1)) {
      return 0;
    }
    if (while_stmt->body &&
        !rewrite_node_names(while_stmt->body, rewrites, rewrite_count, bindings,
                            binding_count, scope, 1)) {
      return 0;
    }
    return 1;
  }

  case AST_FOR_STATEMENT: {
    ForStatement *for_stmt = (ForStatement *)node->data;
    RewriteScope loop_scope;
    if (!for_stmt) {
      return 1;
    }

    memset(&loop_scope, 0, sizeof(loop_scope));
    loop_scope.parent = scope;

    if (for_stmt->initializer &&
        !rewrite_node_names(for_stmt->initializer, rewrites, rewrite_count,
                            bindings, binding_count, &loop_scope, 1)) {
      scope_cleanup(&loop_scope);
      return 0;
    }
    if (for_stmt->condition &&
        !rewrite_node_names(for_stmt->condition, rewrites, rewrite_count,
                            bindings, binding_count, &loop_scope, 1)) {
      scope_cleanup(&loop_scope);
      return 0;
    }
    if (for_stmt->increment &&
        !rewrite_node_names(for_stmt->increment, rewrites, rewrite_count,
                            bindings, binding_count, &loop_scope, 1)) {
      scope_cleanup(&loop_scope);
      return 0;
    }
    if (for_stmt->body &&
        !rewrite_node_names(for_stmt->body, rewrites, rewrite_count, bindings,
                            binding_count, &loop_scope, 1)) {
      scope_cleanup(&loop_scope);
      return 0;
    }

    scope_cleanup(&loop_scope);
    return 1;
  }

  case AST_COMPTIME_FOR: {
    ComptimeForStatement *directive = (ComptimeForStatement *)node->data;
    RewriteScope loop_scope;
    if (!directive) {
      return 1;
    }
    if (directive->sequence &&
        !rewrite_node_names(directive->sequence, rewrites, rewrite_count,
                            bindings, binding_count, scope, 1)) {
      return 0;
    }
    if (directive->range_end &&
        !rewrite_node_names(directive->range_end, rewrites, rewrite_count,
                            bindings, binding_count, scope, 1)) {
      return 0;
    }

    memset(&loop_scope, 0, sizeof(loop_scope));
    loop_scope.parent = scope;
    if (!scope_add_name(&loop_scope, directive->binding_name) ||
        (directive->body &&
         !rewrite_node_names(directive->body, rewrites, rewrite_count,
                             bindings, binding_count, &loop_scope, 1))) {
      scope_cleanup(&loop_scope);
      return 0;
    }
    scope_cleanup(&loop_scope);
    return 1;
  }

  default:
    break;
  }
  return rewrite_branch_names(node, rewrites, rewrite_count, bindings,
                              binding_count, scope);
}

static int rewrite_operator_names(ASTNode *node, const NameRewrite *rewrites,
                              size_t rewrite_count,
                              const NamespaceBinding *bindings,
                              size_t binding_count, RewriteScope *scope) {
  if (!node) {
    return 1;
  }

  switch (node->type) {
  case AST_BINARY_EXPRESSION: {
    BinaryExpression *binary = (BinaryExpression *)node->data;
    if (!binary) {
      return 1;
    }
    return rewrite_node_names(binary->left, rewrites, rewrite_count, bindings,
                              binding_count, scope, 1) &&
           rewrite_node_names(binary->right, rewrites, rewrite_count, bindings,
                              binding_count, scope, 1);
  }

  case AST_UNARY_EXPRESSION: {
    UnaryExpression *unary = (UnaryExpression *)node->data;
    if (!unary) {
      return 1;
    }
    return rewrite_node_names(unary->operand, rewrites, rewrite_count, bindings,
                              binding_count, scope, 1);
  }

  case AST_IMPORT_STR:
    return !import_str_path(node) ||
           rewrite_node_names(import_str_path(node), rewrites, rewrite_count,
                              bindings, binding_count, scope, 1);

  case AST_INDEX_EXPRESSION: {
    ArrayIndexExpression *index_expr = (ArrayIndexExpression *)node->data;
    if (!index_expr) {
      return 1;
    }
    return rewrite_node_names(index_expr->array, rewrites, rewrite_count,
                              bindings, binding_count, scope, 1) &&
           rewrite_node_names(index_expr->index, rewrites, rewrite_count,
                              bindings, binding_count, scope, 1);
  }

  case AST_NEW_EXPRESSION: {
    NewExpression *new_expr = (NewExpression *)node->data;
    if (!new_expr) {
      return 1;
    }
    if (!rewrite_node_names(new_expr->count, rewrites, rewrite_count, bindings,
                            binding_count, scope, 1)) {
      return 0;
    }
    for (size_t e = 0; e < new_expr->extent_count; e++) {
      if (!rewrite_node_names(new_expr->extents[e], rewrites, rewrite_count,
                              bindings, binding_count, scope, 1)) {
        return 0;
      }
    }
    return rewrite_type_string_in_place(&new_expr->type_name, rewrites,
                                        rewrite_count, bindings, binding_count);
  }

  case AST_CAST_EXPRESSION: {
    CastExpression *cast_expr = (CastExpression *)node->data;
    if (!cast_expr) {
      return 1;
    }
    if (!rewrite_type_string_in_place(&cast_expr->type_name, rewrites,
                                      rewrite_count, bindings, binding_count)) {
      return 0;
    }
    return rewrite_node_names(cast_expr->operand, rewrites, rewrite_count,
                              bindings, binding_count, scope, 1);
  }

  case AST_RETURN_STATEMENT: {
    ReturnStatement *ret = (ReturnStatement *)node->data;
    if (!ret || !ret->value) {
      return 1;
    }
    return rewrite_node_names(ret->value, rewrites, rewrite_count, bindings,
                              binding_count, scope, 1);
  }

  default:
    break;
  }
  return rewrite_statement_names(node, rewrites, rewrite_count, bindings,
                                 binding_count, scope);
}

static char *written_member_path(const ASTNode *object, const char *member) {
  char *head = NULL;
  char *path = NULL;
  size_t length;
  if (object && object->type == AST_IDENTIFIER && object->data &&
      ((const Identifier *)object->data)->name) {
    head = strdup(((const Identifier *)object->data)->name);
  } else if (object && object->type == AST_MEMBER_ACCESS && object->data) {
    const MemberAccess *inner = (const MemberAccess *)object->data;
    head = inner->member ? written_member_path(inner->object, inner->member)
                         : NULL;
  }
  if (!head || !member) {
    free(head);
    return NULL;
  }
  length = strlen(head) + strlen(member) + 2;
  path = malloc(length);
  if (path) {
    snprintf(path, length, "%s.%s", head, member);
  }
  free(head);
  return path;
}

static char *resolve_member_path(const ASTNode *object, const char *member,
                                 const NamespaceBinding *bindings,
                                 size_t binding_count,
                                 const RewriteScope *scope,
                                 VariantPath *variant) {
  char *path = written_member_path(object, member);
  char *dot = path ? strchr(path, '.') : NULL;
  char *qualified = NULL;
  size_t consumed = 0;
  if (dot) {
    *dot = '\0';
    if (!scope_contains(scope, path)) {
      *dot = '.';
      qualified = resolve_dotted_name_variant(path, bindings, binding_count,
                                              &consumed, variant);
      if (qualified && path[consumed] != '\0') {
        free(qualified);
        qualified = NULL;
      }
    }
  }
  free(path);
  return qualified;
}

static int retarget_variant_access(ASTNode *node, MemberAccess *member,
                                   const VariantPath *variant) {
  ASTNode *owner = ast_create_identifier(variant->owner, node->location);
  if (!owner || !replace_interned_string(&member->member, variant->variant)) {
    return 0;
  }
  ast_destroy_node(member->object);
  member->object = owner;
  free(node->children);
  node->children = NULL;
  node->child_count = 0;
  node->child_capacity = 0;
  node->child_capacity_owner = NULL;
  ast_add_child(node, owner);
  return 1;
}

static int rewrite_member_names(ASTNode *node, const NameRewrite *rewrites,
                              size_t rewrite_count,
                              const NamespaceBinding *bindings,
                              size_t binding_count, RewriteScope *scope) {
  if (!node) {
    return 1;
  }

  switch (node->type) {
  case AST_MEMBER_ACCESS: {
    MemberAccess *member = (MemberAccess *)node->data;
    ASTNode **old_children = NULL;

    if (!member) {
      return 1;
    }

    if (member->object &&
        !rewrite_node_names(member->object, rewrites, rewrite_count, bindings,
                            binding_count, scope, 1)) {
      return 0;
    }

    if (member->object && binding_count > 0) {
      VariantPath variant = {NULL, NULL};
      char *qualified = resolve_member_path(member->object, member->member,
                                            bindings, binding_count, scope,
                                            &variant);
      if (qualified && variant.owner) {
        free(qualified);
        return retarget_variant_access(node, member, &variant);
      }
      if (qualified) {
        Identifier *identifier = NULL;

        old_children = node->children;
        node->children = NULL;
        node->child_count = 0;

        ast_destroy_node(member->object);
        free(old_children);

        mettle_free_string(member->member);
        free(member);

        identifier = malloc(sizeof(Identifier));
        if (!identifier) {
          free(qualified);
          return 0;
        }
        identifier->name = (char *)string_intern(qualified);
        identifier->scope_id = AST_SCOPE_ID_UNRESOLVED;
        free(qualified);
        if (!identifier->name) {
          free(identifier);
          return 0;
        }

        node->type = AST_IDENTIFIER;
        node->data = identifier;
      }
    }

    return 1;
  }

  default:
    break;
  }
  return rewrite_operator_names(node, rewrites, rewrite_count, bindings,
                                binding_count, scope);
}

static int rewrite_identifier_name(Identifier *identifier,
                                   const NameRewrite *rewrites,
                                   size_t rewrite_count,
                                   const NamespaceBinding *bindings,
                                   size_t binding_count,
                                   RewriteScope *scope) {
  if (!identifier || !identifier->name ||
      scope_contains(scope, identifier->name)) {
    return 1;
  }
  if (probe_capture(identifier->name, rewrites, rewrite_count, scope)) {
    return 1;
  }
  if (strpbrk(identifier->name, "*[(<.")) {
    return rewrite_type_string_in_place(&identifier->name, rewrites,
                                        rewrite_count, bindings, binding_count);
  }
  return rename_string_if_needed(&identifier->name, rewrites, rewrite_count);
}

static int rewrite_call_names(ASTNode *node, const NameRewrite *rewrites,
                              size_t rewrite_count,
                              const NamespaceBinding *bindings,
                              size_t binding_count, RewriteScope *scope) {
  if (!node) {
    return 1;
  }

  switch (node->type) {
  case AST_FUNCTION_CALL: {
    CallExpression *call = (CallExpression *)node->data;
    if (!call) {
      return 1;
    }

    for (size_t i = 0; i < call->type_arg_count; i++) {
      if (!rewrite_type_string_in_place(&call->type_args[i], rewrites,
                                        rewrite_count, bindings,
                                        binding_count)) {
        return 0;
      }
    }

    if (call->object &&
        !rewrite_node_names(call->object, rewrites, rewrite_count, bindings,
                            binding_count, scope, 1)) {
      return 0;
    }

    for (size_t i = 0; i < call->argument_count; i++) {
      if (!rewrite_node_names(call->arguments[i], rewrites, rewrite_count,
                              bindings, binding_count, scope, 1)) {
        return 0;
      }
    }

    if (call->object && binding_count > 0) {
      VariantPath variant = {NULL, NULL};
      char *qualified =
          resolve_member_path(call->object, call->function_name, bindings,
                              binding_count, scope, &variant);
      if (qualified && variant.owner) {
        ASTNode *owner = ast_create_identifier(variant.owner, node->location);
        free(qualified);
        if (!owner || !replace_interned_string(&call->function_name,
                                               variant.variant)) {
          return 0;
        }
        ast_destroy_node(call->object);
        call->object = owner;
        return rebuild_call_children(node);
      }
      if (qualified) {
        if (!replace_interned_string(&call->function_name, qualified)) {
          free(qualified);
          return 0;
        }
        free(qualified);
        call->object = NULL;
        if (!rebuild_call_children(node)) {
          return 0;
        }
        return 1;
      }
    }

    if (!call->object && call->function_name &&
        !scope_contains(scope, call->function_name) &&
        !probe_capture(call->function_name, rewrites, rewrite_count, scope) &&
        !rename_string_if_needed(&call->function_name, rewrites,
                                 rewrite_count)) {
      return 0;
    }

    return 1;
  }

  case AST_AGGREGATE_LITERAL: {
    AggregateLiteral *aggregate = (AggregateLiteral *)node->data;
    if (!aggregate) {
      return 1;
    }
    for (size_t i = 0; i < aggregate->element_count; i++) {
      if (!rewrite_node_names(aggregate->elements[i], rewrites, rewrite_count,
                              bindings, binding_count, scope, 1)) {
        return 0;
      }
    }
    if (aggregate->repeat_count &&
        !rewrite_node_names(aggregate->repeat_count, rewrites, rewrite_count,
                            bindings, binding_count, scope, 1)) {
      return 0;
    }
    return 1;
  }

  case AST_LAMBDA_EXPRESSION:
    return rewrite_function_declaration_names(node, rewrites, rewrite_count,
                                              bindings, binding_count, scope);

  case AST_FUNC_PTR_CALL: {
    FuncPtrCall *fp_call = (FuncPtrCall *)node->data;
    if (!fp_call) {
      return 1;
    }

    if (fp_call->function &&
        !rewrite_node_names(fp_call->function, rewrites, rewrite_count,
                            bindings, binding_count, scope, 1)) {
      return 0;
    }
    for (size_t i = 0; i < fp_call->argument_count; i++) {
      if (!rewrite_node_names(fp_call->arguments[i], rewrites, rewrite_count,
                              bindings, binding_count, scope, 1)) {
        return 0;
      }
    }
    return 1;
  }

  case AST_GPU_LAUNCH:
    for (size_t i = 0; i < node->child_count; i++) {
      if (!rewrite_node_names(node->children[i], rewrites, rewrite_count,
                              bindings, binding_count, scope, 1)) {
        return 0;
      }
    }
    return 1;

  case AST_IDENTIFIER:
    return rewrite_identifier_name((Identifier *)node->data, rewrites,
                                   rewrite_count, bindings, binding_count,
                                   scope);

  default:
    break;
  }
  return rewrite_member_names(node, rewrites, rewrite_count, bindings,
                              binding_count, scope);
}

static int rewrite_node_names(ASTNode *node, const NameRewrite *rewrites,
                              size_t rewrite_count,
                              const NamespaceBinding *bindings,
                              size_t binding_count, RewriteScope *scope,
                              int program_creates_scope) {
  if (!node) {
    return 1;
  }

  switch (node->type) {
  case AST_PROGRAM:
    return rewrite_program_names(node, rewrites, rewrite_count, bindings,
                                 binding_count, scope, program_creates_scope);

  case AST_VAR_DECLARATION: {
    VarDeclaration *var_decl = (VarDeclaration *)node->data;
    if (!var_decl) {
      return 1;
    }

    if (!rewrite_type_string_in_place(&var_decl->type_name, rewrites,
                                      rewrite_count, bindings, binding_count)) {
      return 0;
    }

    if (var_decl->initializer &&
        !rewrite_node_names(var_decl->initializer, rewrites, rewrite_count,
                            bindings, binding_count, scope, 1)) {
      return 0;
    }

    if (scope) {
      return scope_add_name(scope, var_decl->name);
    }

    return rename_string_if_needed(&var_decl->name, rewrites, rewrite_count);
  }

  case AST_FUNCTION_DECLARATION:
  case AST_METHOD_DECLARATION:
  case AST_STRUCT_DECLARATION:
  case AST_ENUM_DECLARATION:
  case AST_TYPE_DECLARATION:
  case AST_EFFECT_DECLARATION:
  case AST_TRAIT_DECLARATION:
  case AST_IMPL_DECLARATION:
    return rewrite_declaration_names(node, rewrites, rewrite_count, bindings,
                                     binding_count, scope);

  case AST_ASSIGNMENT: {
    Assignment *assignment = (Assignment *)node->data;
    if (!assignment) {
      return 1;
    }

    if (assignment->target &&
        !rewrite_node_names(assignment->target, rewrites, rewrite_count,
                            bindings, binding_count, scope, 1)) {
      return 0;
    }

    if (assignment->value &&
        !rewrite_node_names(assignment->value, rewrites, rewrite_count, bindings,
                            binding_count, scope, 1)) {
      return 0;
    }

    if (assignment->variable_name &&
        !scope_contains(scope, assignment->variable_name) &&
        !probe_capture(assignment->variable_name, rewrites, rewrite_count,
                       scope) &&
        !rename_string_if_needed(&assignment->variable_name, rewrites,
                                 rewrite_count)) {
      return 0;
    }

    return 1;
  }

  default:
    break;
  }
  return rewrite_call_names(node, rewrites, rewrite_count, bindings,
                            binding_count, scope);
}

static int rewrite_type_param_texts(char **traits, char **defaults,
                                    size_t count, const NameRewrite *rewrites,
                                    size_t rewrite_count,
                                    const NamespaceBinding *bindings,
                                    size_t binding_count) {
  for (size_t i = 0; i < count; i++) {
    if ((traits &&
         !rewrite_type_string_in_place(&traits[i], rewrites, rewrite_count,
                                       bindings, binding_count)) ||
        (defaults &&
         !rewrite_type_string_in_place(&defaults[i], rewrites, rewrite_count,
                                       bindings, binding_count))) {
      return 0;
    }
  }
  return 1;
}

static int rewrite_member_functions(ASTNode **methods, size_t count,
                                    const NameRewrite *rewrites,
                                    size_t rewrite_count,
                                    const NamespaceBinding *bindings,
                                    size_t binding_count,
                                    RewriteScope *scope) {
  RewriteScope members;
  memset(&members, 0, sizeof(members));
  members.parent = scope;
  for (size_t i = 0; i < count; i++) {
    if (!rewrite_node_names(methods[i], rewrites, rewrite_count, bindings,
                            binding_count, &members, 1)) {
      return 0;
    }
  }
  return 1;
}

static int rewrite_declaration_names(ASTNode *node,
                                     const NameRewrite *rewrites,
                                     size_t rewrite_count,
                                     const NamespaceBinding *bindings,
                                     size_t binding_count,
                                     RewriteScope *scope) {
  switch (node->type) {
  case AST_FUNCTION_DECLARATION:
  case AST_METHOD_DECLARATION:
    return rewrite_function_declaration_names(
        node, rewrites, rewrite_count, bindings, binding_count, scope);
  case AST_STRUCT_DECLARATION: {
    StructDeclaration *struct_decl = (StructDeclaration *)node->data;
    if (!struct_decl) {
      return 1;
    }

    if (!scope &&
        !rename_string_if_needed(&struct_decl->name, rewrites, rewrite_count)) {
      return 0;
    }

    for (size_t i = 0; i < struct_decl->field_count; i++) {
      if (!rewrite_type_string_in_place(&struct_decl->field_types[i], rewrites,
                                        rewrite_count, bindings,
                                        binding_count)) {
        return 0;
      }
    }

    if (!rename_string_if_needed(&struct_decl->variant_enum, rewrites,
                                 rewrite_count) ||
        !rewrite_type_param_texts(struct_decl->type_param_traits,
                                  struct_decl->type_param_defaults,
                                  struct_decl->type_param_count, rewrites,
                                  rewrite_count, bindings, binding_count)) {
      return 0;
    }

    return rewrite_member_functions(struct_decl->methods,
                                    struct_decl->method_count, rewrites,
                                    rewrite_count, bindings, binding_count,
                                    scope);
  }

  case AST_TYPE_DECLARATION: {
    TypeDeclaration *type_decl = (TypeDeclaration *)node->data;
    if (!type_decl) {
      return 1;
    }
    if (!scope &&
        !rename_string_if_needed(&type_decl->name, rewrites, rewrite_count)) {
      return 0;
    }
    if (!rewrite_type_string_in_place(&type_decl->base_type, rewrites,
                                      rewrite_count, bindings,
                                      binding_count)) {
      return 0;
    }
    if (type_decl->predicate &&
        !rewrite_node_names(type_decl->predicate, rewrites, rewrite_count,
                            bindings, binding_count, scope, 1)) {
      return 0;
    }
    return 1;
  }

  case AST_ENUM_DECLARATION: {
    EnumDeclaration *enum_decl = (EnumDeclaration *)node->data;
    if (!enum_decl) {
      return 1;
    }

    if (!scope &&
        !rename_string_if_needed(&enum_decl->name, rewrites, rewrite_count)) {
      return 0;
    }

    if (!scope) {
      for (size_t i = 0; i < enum_decl->variant_count; i++) {
        if (!rename_string_if_needed(&enum_decl->variants[i].bare_name,
                                     rewrites, rewrite_count)) {
          return 0;
        }
      }
    }

    if (!rewrite_type_param_texts(NULL, enum_decl->type_param_defaults,
                                  enum_decl->type_param_count, rewrites,
                                  rewrite_count, bindings, binding_count)) {
      return 0;
    }
    for (size_t i = 0; i < enum_decl->variant_count; i++) {
      if (!rewrite_type_string_in_place(&enum_decl->variants[i].payload_type,
                                        rewrites, rewrite_count, bindings,
                                        binding_count)) {
        return 0;
      }
      if (enum_decl->variants[i].value &&
          !rewrite_node_names(enum_decl->variants[i].value, rewrites,
                              rewrite_count, bindings, binding_count, scope,
                              1)) {
        return 0;
      }
    }

    return 1;
  }

  case AST_EFFECT_DECLARATION: {
    EffectDeclaration *effect_decl = (EffectDeclaration *)node->data;
    if (!effect_decl) {
      return 1;
    }
    if (!scope &&
        !rename_string_if_needed(&effect_decl->name, rewrites, rewrite_count)) {
      return 0;
    }
    return 1;
  }

  case AST_TRAIT_DECLARATION: {
    TraitDeclaration *trait_decl = (TraitDeclaration *)node->data;
    if (!trait_decl) {
      return 1;
    }

    if (!scope &&
        !rename_string_if_needed(&trait_decl->name, rewrites, rewrite_count)) {
      return 0;
    }

    if (!rewrite_type_param_texts(trait_decl->type_param_traits,
                                  trait_decl->type_param_defaults,
                                  trait_decl->type_param_count, rewrites,
                                  rewrite_count, bindings, binding_count)) {
      return 0;
    }

    return rewrite_member_functions(trait_decl->methods,
                                    trait_decl->method_count, rewrites,
                                    rewrite_count, bindings, binding_count,
                                    scope);
  }

  case AST_IMPL_DECLARATION: {
    ImplDeclaration *impl_decl = (ImplDeclaration *)node->data;
    if (!impl_decl) {
      return 1;
    }

    if (!rewrite_type_string_in_place(&impl_decl->trait_name, rewrites,
                                      rewrite_count, bindings, binding_count)) {
      return 0;
    }

    if (!rewrite_type_string_in_place(&impl_decl->for_type_name, rewrites,
                                      rewrite_count, bindings,
                                      binding_count)) {
      return 0;
    }

    if (!rewrite_type_param_texts(impl_decl->type_param_traits, NULL,
                                  impl_decl->type_param_count, rewrites,
                                  rewrite_count, bindings, binding_count)) {
      return 0;
    }

    return rewrite_member_functions(impl_decl->methods,
                                    impl_decl->method_count, rewrites,
                                    rewrite_count, bindings, binding_count,
                                    scope);
  }
  default:
    return 1;
  }
}

static int rewrite_function_declaration_names(ASTNode *node,
                                              const NameRewrite *rewrites,
                                              size_t rewrite_count,
                                              const NamespaceBinding *bindings,
                                              size_t binding_count,
                                              RewriteScope *scope) {
  switch (node->type) {
  case AST_LAMBDA_EXPRESSION:
  case AST_FUNCTION_DECLARATION:
  case AST_METHOD_DECLARATION: {
    FunctionDeclaration *func_decl = (FunctionDeclaration *)node->data;
    RewriteScope function_scope;

    if (!func_decl) {
      return 1;
    }

    if (!scope && func_decl->name &&
        !rename_string_if_needed(&func_decl->name, rewrites, rewrite_count)) {
      return 0;
    }

    if (!rewrite_type_string_in_place(&func_decl->return_type, rewrites,
                                      rewrite_count, bindings, binding_count)) {
      return 0;
    }

    for (size_t i = 0; i < func_decl->parameter_count; i++) {
      if (!rewrite_type_string_in_place(&func_decl->parameter_types[i], rewrites,
                                        rewrite_count, bindings,
                                        binding_count)) {
        return 0;
      }
    }

    if (!rewrite_type_param_texts(func_decl->type_param_traits,
                                  func_decl->type_param_defaults,
                                  func_decl->type_param_count, rewrites,
                                  rewrite_count, bindings, binding_count)) {
      return 0;
    }

    {
      char **clauses[4] = {func_decl->effects_with, func_decl->effects_forbids,
                           func_decl->effects_requires,
                           func_decl->effects_provides};
      size_t counts[4] = {
          func_decl->effects_with_count, func_decl->effects_forbids_count,
          func_decl->effects_requires_count, func_decl->effects_provides_count};
      for (size_t c = 0; c < 4; c++) {
        for (size_t i = 0; i < counts[c]; i++) {
          if (!rename_string_if_needed(&clauses[c][i], rewrites,
                                       rewrite_count)) {
            return 0;
          }
        }
      }
    }

    memset(&function_scope, 0, sizeof(function_scope));
    function_scope.parent = scope;
    for (size_t i = 0; i < func_decl->parameter_count; i++) {
      if (!scope_add_name(&function_scope, func_decl->parameter_names[i])) {
        scope_cleanup(&function_scope);
        return 0;
      }
    }

    if (func_decl->body &&
        !rewrite_program_names(func_decl->body, rewrites, rewrite_count,
                               bindings, binding_count, &function_scope, 0)) {
      scope_cleanup(&function_scope);
      return 0;
    }

    scope_cleanup(&function_scope);
    return 1;
  }
  default:
    return 1;
  }
}

static int preserve_extern_link_name(ASTNode *decl) {
  char **link_name = NULL;
  const char *decl_name = NULL;

  if (!decl || !decl->data) {
    return 1;
  }

  if (decl->type == AST_FUNCTION_DECLARATION) {
    FunctionDeclaration *func = (FunctionDeclaration *)decl->data;
    if (!func->is_extern) {
      return 1;
    }
    link_name = &func->link_name;
    decl_name = func->name;
  } else if (decl->type == AST_VAR_DECLARATION) {
    VarDeclaration *var = (VarDeclaration *)decl->data;
    if (!var->is_extern) {
      return 1;
    }
    link_name = &var->link_name;
    decl_name = var->name;
  } else {
    return 1;
  }

  if (!decl_name || (*link_name && (*link_name)[0] != '\0')) {
    return 1;
  }

  *link_name = strdup(decl_name);
  return *link_name != NULL;
}

static int entered_by_hardware(const ASTNode *decl) {
  const FunctionDeclaration *fd = NULL;
  if (!decl || decl->type != AST_FUNCTION_DECLARATION || !decl->data) {
    return 0;
  }
  fd = (const FunctionDeclaration *)decl->data;
  return fd->is_interrupt && fd->name &&
         (strcmp(fd->name, "mettle_trap") == 0 ||
          strncmp(fd->name, "mettle_trap_", 12) == 0);
}

static int collect_namespaced_rewrites(NameRewrite **rewrites,
                                       size_t *rewrite_count,
                                       size_t *rewrite_capacity,
                                       ASTNode *decl, const char *alias) {
  const char *decl_name = NULL;
  char *qualified_name = NULL;

  if (!decl || !alias) {
    return 1;
  }

  if (!preserve_extern_link_name(decl)) {
    return 0;
  }

  decl_name = get_declaration_name(decl);
  if (decl_name && !entered_by_hardware(decl)) {
    qualified_name = build_qualified_name(alias, decl_name);
    if (!qualified_name ||
        !add_name_rewrite(rewrites, rewrite_count, rewrite_capacity, decl_name,
                          qualified_name)) {
      free(qualified_name);
      return 0;
    }
    free(qualified_name);
  }

  if (decl->type == AST_ENUM_DECLARATION) {
    EnumDeclaration *enum_decl = (EnumDeclaration *)decl->data;
    if (enum_decl) {
      for (size_t i = 0; i < enum_decl->variant_count; i++) {
        qualified_name =
            build_qualified_name(alias, enum_decl->variants[i].bare_name);
        if (!qualified_name ||
            !add_name_rewrite(rewrites, rewrite_count, rewrite_capacity,
                              enum_decl->variants[i].bare_name, qualified_name)) {
          free(qualified_name);
          return 0;
        }
        free(qualified_name);
      }
    }
  }

  return 1;
}

static int add_namespace_members_for_declaration(
    NamespaceBinding **bindings, size_t *binding_count,
    size_t *binding_capacity, ASTNode *decl, const char *alias) {
  const char *decl_name = NULL;

  if (!decl || !alias) {
    return 1;
  }

  decl_name = get_declaration_name(decl);
  if (decl_name &&
      !add_namespace_binding_member(bindings, binding_count, binding_capacity,
                                    alias, decl_name, NULL, NULL)) {
    return 0;
  }

  if (decl->type == AST_ENUM_DECLARATION) {
    EnumDeclaration *enum_decl = (EnumDeclaration *)decl->data;
    if (enum_decl) {
      for (size_t i = 0; i < enum_decl->variant_count; i++) {
        if (!add_namespace_binding_member(
                bindings, binding_count, binding_capacity, alias,
                enum_decl->variants[i].bare_name, enum_decl->name,
                enum_decl->variants[i].name)) {
          return 0;
        }
      }
    }
  }

  return 1;
}

static char *build_private_import_name(const char *module_path,
                                       const char *name) {
  if (!name) {
    return NULL;
  }

  unsigned long long hash =
      (unsigned long long)mettle_fnv1a_hash(module_path ? module_path : "");
  size_t capacity = strlen(name) + 64;
  char *private_name = malloc(capacity);
  if (!private_name) {
    return NULL;
  }

  snprintf(private_name, capacity, "__import_%llx_%s", hash, name);
  return private_name;
}

static int import_selected_name(const ImportDeclaration *import_decl,
                                const char *name) {
  if (!import_decl || !name) {
    return 0;
  }

  for (size_t i = 0; i < import_decl->selected_count; i++) {
    if (strcmp(import_decl->selected_names[i], name) == 0) {
      return 1;
    }
  }

  return 0;
}

static int declaration_is_public_for_import(
    const ImportDeclaration *import_decl, ASTNode *decl, int has_any_export) {
  const char *name = get_declaration_name(decl);

  if (!name) {
    return 1;
  }

  if (import_decl && import_decl->selected_count > 0) {
    return import_selected_name(import_decl, name);
  }

  if (has_any_export) {
    return is_declaration_exported(decl);
  }

  return 1;
}

static int same_source_position(const ASTNode *a, const ASTNode *b) {
  const char *fa = a->location.filename;
  const char *fb = b->location.filename;
  return fa && fb && strcmp(fa, fb) == 0 && a->location.line == b->location.line &&
         a->location.column == b->location.column;
}

static int declaration_private_copy_present(ASTNode *const *declarations,
                                            size_t count, ASTNode *decl) {
  const char *name = get_declaration_name(decl);
  int present = 0;
  int is_private = name && strncmp(name, "__import_", 9) == 0;
  if (decl->type == AST_COMPTIME_FOR) {
    for (size_t i = 0; i < count; i++) {
      if (declarations[i] && declarations[i]->type == AST_COMPTIME_FOR &&
          same_source_position(declarations[i], decl)) {
        return 1;
      }
    }
    return 0;
  }
  if (!name) {
    return 0;
  }
  for (size_t i = 0; i < count; i++) {
    const char *other = get_declaration_name(declarations[i]);
    const char *file = declarations[i]->location.filename;
    if (declarations[i]->type == decl->type && other &&
        strcmp(other, name) == 0 &&
        (is_private ||
         (file && decl->location.filename &&
          strcmp(file, decl->location.filename) == 0 &&
          declarations[i]->location.line == decl->location.line &&
          declarations[i]->location.column == decl->location.column))) {
      present = 1;
      if (!decl->check_only) {
        declarations[i]->check_only = 0;
      }
    }
  }
  return present;
}

static const char *declaration_origin_path(const ASTNode *decl,
                                           const char *importing_path) {
  return decl->location.filename ? decl->location.filename : importing_path;
}

static int collect_private_dependency_rewrites(
    NameRewrite **rewrites, size_t *rewrite_count, size_t *rewrite_capacity,
    ASTNode *decl, const char *module_path) {
  const char *decl_name = NULL;
  char *private_name = NULL;

  if (!decl) {
    return 1;
  }

  if (!preserve_extern_link_name(decl)) {
    return 0;
  }

  decl_name = get_declaration_name(decl);
  if (entered_by_hardware(decl) ||
      (decl_name && strncmp(decl_name, "__import_", 9) == 0)) {
    return 1;
  }
  if (decl_name) {
    private_name = build_private_import_name(module_path, decl_name);
    if (!private_name ||
        !add_name_rewrite(rewrites, rewrite_count, rewrite_capacity, decl_name,
                          private_name)) {
      free(private_name);
      return 0;
    }
    free(private_name);
  }

  if (decl->type == AST_ENUM_DECLARATION) {
    EnumDeclaration *enum_decl = (EnumDeclaration *)decl->data;
    if (enum_decl) {
      for (size_t i = 0; i < enum_decl->variant_count; i++) {
        private_name =
            build_private_import_name(module_path, enum_decl->variants[i].bare_name);
        if (!private_name ||
            !add_name_rewrite(rewrites, rewrite_count, rewrite_capacity,
                              enum_decl->variants[i].bare_name, private_name)) {
          free(private_name);
          return 0;
        }
        free(private_name);
      }
    }
  }

  return 1;
}

typedef struct {
  char *key;
  char *value;
  int resolved;
} ImportPathCacheEntry;

static ImportPathCacheEntry *g_import_path_cache = NULL;
static size_t g_import_path_cache_count = 0;
static size_t g_import_path_cache_capacity = 0;

typedef struct {
  const char *path;
  const char *module;
} ModuleNameEntry;

static ModuleNameEntry *g_module_names = NULL;
static size_t g_module_name_count = 0;
static size_t g_module_name_capacity = 0;

static void module_name_registry_reset(void) {
  free(g_module_names);
  g_module_names = NULL;
  g_module_name_count = 0;
  g_module_name_capacity = 0;
}

static void module_name_registry_record(const char *resolved_path,
                                        const char *module_name) {
  if (!resolved_path || !module_name) {
    return;
  }
  const char *path = string_intern(resolved_path);
  if (!path) {
    return;
  }
  for (size_t i = 0; i < g_module_name_count; i++) {
    if (g_module_names[i].path == path) {
      return;
    }
  }
  if (g_module_name_count == g_module_name_capacity) {
    size_t next = g_module_name_capacity ? g_module_name_capacity * 2 : 32;
    ModuleNameEntry *grown =
        realloc(g_module_names, next * sizeof(ModuleNameEntry));
    if (!grown) {
      return;
    }
    g_module_names = grown;
    g_module_name_capacity = next;
  }
  g_module_names[g_module_name_count].path = path;
  g_module_names[g_module_name_count].module = string_intern(module_name);
  g_module_name_count++;
}

size_t import_resolver_file_count(void) { return g_module_name_count; }

const char *import_resolver_file_at(size_t index) {
  return index < g_module_name_count ? g_module_names[index].path : NULL;
}

const char *import_resolver_module_for_file(const char *resolved_path) {
  if (!resolved_path || !g_module_names) {
    return NULL;
  }
  for (size_t i = 0; i < g_module_name_count; i++) {
    if (g_module_names[i].path == resolved_path ||
        strcmp(g_module_names[i].path, resolved_path) == 0) {
      return g_module_names[i].module;
    }
  }
  return NULL;
}

static char **g_privatized_modules = NULL;
static size_t g_privatized_module_count = 0;
static size_t g_privatized_module_capacity = 0;


static int path_set_add(char ***paths, size_t *count, size_t *capacity,
                        const char *path);
static int path_set_contains(char **paths, size_t count, const char *path);

typedef struct {
  const char *alias;
  const char *path;
  const char *prefix;
} AliasPrefix;

static AliasPrefix *g_alias_prefixes = NULL;
static size_t g_alias_prefix_count = 0;

static int alias_prefix_taken(const char *prefix) {
  for (size_t i = 0; i < g_alias_prefix_count; i++) {
    if (strcmp(g_alias_prefixes[i].prefix, prefix) == 0) {
      return 1;
    }
  }
  return 0;
}

static const char *alias_prefix(const char *alias, const char *path) {
  AliasPrefix *grown;
  size_t length = strlen(alias) + 24;
  char *candidate;
  const char *prefix;
  for (size_t i = 0; i < g_alias_prefix_count; i++) {
    if (strcmp(g_alias_prefixes[i].alias, alias) == 0 &&
        strcmp(g_alias_prefixes[i].path, path) == 0) {
      return g_alias_prefixes[i].prefix;
    }
  }
  candidate = malloc(length);
  grown = realloc(g_alias_prefixes,
                  (g_alias_prefix_count + 1) * sizeof(AliasPrefix));
  if (!candidate || !grown) {
    free(candidate);
    g_alias_prefixes = grown ? grown : g_alias_prefixes;
    return alias;
  }
  g_alias_prefixes = grown;
  snprintf(candidate, length, "%s", alias);
  for (unsigned n = 2; alias_prefix_taken(candidate); n++) {
    snprintf(candidate, length, "%s%u", alias, n);
  }
  prefix = string_intern(candidate);
  free(candidate);
  g_alias_prefixes[g_alias_prefix_count].alias = string_intern(alias);
  g_alias_prefixes[g_alias_prefix_count].path = string_intern(path);
  g_alias_prefixes[g_alias_prefix_count].prefix = prefix;
  g_alias_prefix_count++;
  return prefix;
}

typedef struct {
  const ASTNode *node;
  const char *module;
  const char *source_name;
  size_t index;
  int exported;
} DeclOrigin;

static DeclOrigin *g_decl_origins = NULL;
static size_t g_decl_origin_count = 0;
static size_t g_decl_origin_slots = 0;

static size_t decl_origin_slot(const DeclOrigin *table, size_t slots,
                               const ASTNode *node) {
  size_t at = (size_t)(((uintptr_t)node >> 4) * 11400714819323198485ull) &
              (slots - 1);
  while (table[at].node && table[at].node != node) {
    at = (at + 1) & (slots - 1);
  }
  return at;
}

static void record_decl_origin(DeclOrigin origin) {
  size_t at;
  if ((g_decl_origin_count + 1) * 2 > g_decl_origin_slots) {
    size_t slots = g_decl_origin_slots ? g_decl_origin_slots * 2 : 1024;
    DeclOrigin *grown = calloc(slots, sizeof(DeclOrigin));
    if (!grown) {
      return;
    }
    for (size_t i = 0; i < g_decl_origin_slots; i++) {
      if (g_decl_origins[i].node) {
        grown[decl_origin_slot(grown, slots, g_decl_origins[i].node)] =
            g_decl_origins[i];
      }
    }
    free(g_decl_origins);
    g_decl_origins = grown;
    g_decl_origin_slots = slots;
  }
  at = decl_origin_slot(g_decl_origins, g_decl_origin_slots, origin.node);
  g_decl_origin_count += g_decl_origins[at].node == NULL;
  g_decl_origins[at] = origin;
}

static const DeclOrigin *find_decl_origin(const ASTNode *node) {
  size_t at;
  if (!g_decl_origin_slots) {
    return NULL;
  }
  at = decl_origin_slot(g_decl_origins, g_decl_origin_slots, node);
  return g_decl_origins[at].node ? &g_decl_origins[at] : NULL;
}

static void record_module_origins(const Program *program, const char *path,
                                  int has_exports) {
  const char *module = string_intern(path ? path : "");
  for (size_t i = 0; program && i < program->declaration_count; i++) {
    ASTNode *decl = program->declarations[i];
    const char *name = get_declaration_name(decl);
    DeclOrigin origin = {decl, module, name ? string_intern(name) : NULL, i,
                         !has_exports || is_declaration_exported(decl)};
    record_decl_origin(origin);
  }
}

typedef struct {
  const char *importer;
  const char *module;
  const char **selected;
  size_t selected_count;
} ImportLink;

static ImportLink *g_import_links = NULL;
static size_t g_import_link_count = 0;

static void record_import_link(const char *importer, const char *module,
                               const ImportDeclaration *import_decl) {
  ImportLink *grown = realloc(g_import_links,
                              (g_import_link_count + 1) * sizeof(ImportLink));
  ImportLink *link;
  if (!grown) {
    return;
  }
  g_import_links = grown;
  link = &g_import_links[g_import_link_count++];
  link->importer = string_intern(importer ? importer : "");
  link->module = string_intern(module);
  link->selected_count = import_decl->selected_count;
  link->selected = calloc(import_decl->selected_count + 1, sizeof(char *));
  for (size_t i = 0; link->selected && i < import_decl->selected_count; i++) {
    link->selected[i] = string_intern(import_decl->selected_names[i]);
  }
}

static int module_reaches(const char *from, const char *module,
                          const char *name, unsigned char *walked) {
  for (size_t i = 0; i < g_import_link_count; i++) {
    const ImportLink *link = &g_import_links[i];
    if (walked[i] || strcmp(link->importer, from) != 0) {
      continue;
    }
    walked[i] = 1;
    if (link->selected_count > 0) {
      for (size_t s = 0; strcmp(link->module, module) == 0 && link->selected &&
                         s < link->selected_count;
           s++) {
        if (strcmp(link->selected[s], name) == 0) {
          return 1;
        }
      }
      continue;
    }
    if (strcmp(link->module, module) == 0 ||
        module_reaches(link->module, module, name, walked)) {
      return 1;
    }
  }
  return 0;
}

typedef struct {
  const char *expected;
  const char *actual;
  const char *module;
  const char *source_name;
  int exported;
} MethodName;

static MethodName *g_method_names = NULL;
static size_t g_method_name_count = 0;
static const char *g_root_module = NULL;

static int method_name_visible(const MethodName *method, const char *from) {
  unsigned char *walked;
  int visible;
  if (!from) {
    return 1;
  }
  if (strcmp(from, method->module) == 0) {
    return 1;
  }
  if (!method->exported) {
    return 0;
  }
  walked = calloc(g_import_link_count + 1, 1);
  if (!walked) {
    return 0;
  }
  visible = module_reaches(from, method->module, method->source_name, walked);
  free(walked);
  return visible;
}

const char *import_resolver_method_name(const char *expected,
                                        const char *from_file,
                                        int expected_exists,
                                        const char **hidden_in) {
  const char *from = from_file ? from_file : g_root_module;
  for (size_t i = 0; expected && i < g_method_name_count; i++) {
    if (strcmp(g_method_names[i].expected, expected) != 0) {
      continue;
    }
    if (expected_exists &&
        (!from || strcmp(from, g_method_names[i].module) != 0)) {
      continue;
    }
    if (method_name_visible(&g_method_names[i], from)) {
      return g_method_names[i].actual;
    }
    if (hidden_in) {
      *hidden_in = g_method_names[i].module;
    }
  }
  return NULL;
}

typedef struct {
  const char *name;
  const char *shown;
} ShownName;

static ShownName *g_shown_names = NULL;
static size_t g_shown_slots = 0;
static size_t g_shown_count = 0;

static void forget_import_identities(void) {
  free(g_alias_prefixes);
  g_alias_prefixes = NULL;
  g_alias_prefix_count = 0;
  free(g_decl_origins);
  g_decl_origins = NULL;
  g_decl_origin_count = 0;
  g_decl_origin_slots = 0;
  for (size_t i = 0; i < g_import_link_count; i++) {
    free((void *)g_import_links[i].selected);
  }
  free(g_import_links);
  g_import_links = NULL;
  g_import_link_count = 0;
  free(g_method_names);
  g_method_names = NULL;
  g_method_name_count = 0;
  free(g_shown_names);
  g_shown_names = NULL;
  g_shown_slots = 0;
  g_shown_count = 0;
  g_root_module = NULL;
}

typedef struct {
  char *path;
  char **names;
  size_t name_count;
  size_t name_capacity;
} PublicNames;

static PublicNames *g_public_names = NULL;
static size_t g_public_name_count = 0;
static size_t g_public_name_capacity = 0;
static char **g_skipped_imports = NULL;
static size_t g_skipped_import_count = 0;
static size_t g_skipped_import_capacity = 0;

static PublicNames *public_names_for(const char *path, int create) {
  for (size_t i = 0; i < g_public_name_count; i++) {
    if (strcmp(g_public_names[i].path, path) == 0) {
      return &g_public_names[i];
    }
  }
  if (!create) {
    return NULL;
  }
  if (g_public_name_count == g_public_name_capacity) {
    size_t capacity = g_public_name_capacity ? g_public_name_capacity * 2 : 16;
    PublicNames *grown = realloc(g_public_names, capacity * sizeof(PublicNames));
    if (!grown) {
      return NULL;
    }
    g_public_names = grown;
    g_public_name_capacity = capacity;
  }
  PublicNames *entry = &g_public_names[g_public_name_count];
  memset(entry, 0, sizeof(*entry));
  entry->path = mettle_strdup(path);
  if (!entry->path) {
    return NULL;
  }
  g_public_name_count++;
  return entry;
}

static void note_public_name(PublicNames *entry, const char *name) {
  if (!entry || !name || strncmp(name, "__import_", 9) == 0) {
    return;
  }
  if (entry->name_count == entry->name_capacity) {
    size_t capacity = entry->name_capacity ? entry->name_capacity * 2 : 64;
    char **grown = realloc(entry->names, capacity * sizeof(char *));
    if (!grown) {
      return;
    }
    entry->names = grown;
    entry->name_capacity = capacity;
  }
  char *held = mettle_strdup(name);
  if (held) {
    entry->names[entry->name_count++] = held;
  }
}

static void note_skipped_import(const char *path) {
  if (g_skipped_import_count == g_skipped_import_capacity) {
    size_t capacity =
        g_skipped_import_capacity ? g_skipped_import_capacity * 2 : 16;
    char **grown = realloc(g_skipped_imports, capacity * sizeof(char *));
    if (!grown) {
      return;
    }
    g_skipped_imports = grown;
    g_skipped_import_capacity = capacity;
  }
  char *held = mettle_strdup(path);
  if (held) {
    g_skipped_imports[g_skipped_import_count++] = held;
  }
}

static int skipped_import_declares(size_t from, const char *name) {
  for (size_t i = from; i < g_skipped_import_count; i++) {
    PublicNames *entry = public_names_for(g_skipped_imports[i], 0);
    if (entry && path_set_contains(entry->names, entry->name_count, name)) {
      return 1;
    }
  }
  return 0;
}

static PublicNames *public_names_entry(int import_succeeded,
                                       const ImportDeclaration *import_decl,
                                       const char *path) {
  if (!import_succeeded || import_decl->namespace_alias ||
      import_decl->selected_count != 0) {
    return NULL;
  }
  return public_names_for(path, 1);
}

static void public_names_reset(void) {
  for (size_t i = 0; i < g_public_name_count; i++) {
    free(g_public_names[i].path);
    free_string_array(g_public_names[i].names, g_public_names[i].name_count);
  }
  free(g_public_names);
  g_public_names = NULL;
  g_public_name_count = 0;
  g_public_name_capacity = 0;
  free_string_array(g_skipped_imports, g_skipped_import_count);
  g_skipped_imports = NULL;
  g_skipped_import_count = 0;
  g_skipped_import_capacity = 0;
}

static void import_path_cache_reset(void) {
  for (size_t i = 0; i < g_import_path_cache_count; i++) {
    free(g_import_path_cache[i].key);
    free(g_import_path_cache[i].value);
  }
  free(g_import_path_cache);
  g_import_path_cache = NULL;
  g_import_path_cache_count = 0;
  g_import_path_cache_capacity = 0;
}

static char *import_path_cache_make_key(const char *current_file_path,
                                        const char *import_path) {
  const char *cur = current_file_path ? current_file_path : "";
  size_t cur_len = strlen(cur);
  size_t imp_len = strlen(import_path);
  char *key = malloc(cur_len + 1 + imp_len + 1);
  if (!key) {
    return NULL;
  }
  memcpy(key, cur, cur_len);
  key[cur_len] = '\n';
  memcpy(key + cur_len + 1, import_path, imp_len);
  key[cur_len + 1 + imp_len] = '\0';
  return key;
}

static char *resolve_import_path_uncached(ImportContext *ctx,
                                          const char *current_file_path,
                                          const char *import_path);

static char *resolve_import_path(ImportContext *ctx,
                                 const char *current_file_path,
                                 const char *import_path) {
  if (!import_path || import_path[0] == '\0') {
    return NULL;
  }

  char *key = import_path_cache_make_key(current_file_path, import_path);
  if (key) {
    for (size_t i = 0; i < g_import_path_cache_count; i++) {
      if (strcmp(g_import_path_cache[i].key, key) == 0) {
        free(key);
        const char *cached = g_import_path_cache[i].value;
        if (!cached) {
          return NULL;
        }
        size_t n = strlen(cached) + 1;
        char *copy = malloc(n);
        if (copy) {
          memcpy(copy, cached, n);
        }
        return copy;
      }
    }
  }

  char *resolved =
      resolve_import_path_uncached(ctx, current_file_path, import_path);

  if (key) {
    if (g_import_path_cache_count >= g_import_path_cache_capacity) {
      size_t new_cap =
          g_import_path_cache_capacity == 0 ? 32
                                            : g_import_path_cache_capacity * 2;
      ImportPathCacheEntry *grown = realloc(
          g_import_path_cache, new_cap * sizeof(ImportPathCacheEntry));
      if (grown) {
        g_import_path_cache = grown;
        g_import_path_cache_capacity = new_cap;
      }
    }
    if (g_import_path_cache_count < g_import_path_cache_capacity) {
      char *value_copy = NULL;
      if (resolved) {
        size_t n = strlen(resolved) + 1;
        value_copy = malloc(n);
        if (value_copy) {
          memcpy(value_copy, resolved, n);
        }
      }
      if (resolved == NULL || value_copy != NULL) {
        g_import_path_cache[g_import_path_cache_count].key = key;
        g_import_path_cache[g_import_path_cache_count].value = value_copy;
        g_import_path_cache[g_import_path_cache_count].resolved = 1;
        g_import_path_cache_count++;
        key = NULL;
      } else {
        free(value_copy);
      }
    }
    free(key);
  }

  return resolved;
}

static char *resolve_std_variant(ImportContext *ctx, const char *import_path,
                                 const char *suffix) {
  size_t base_len = strlen(import_path);
  size_t suffix_len = strlen(suffix);
  char *variant = malloc(base_len + suffix_len + 1);
  char *candidate = NULL;
  char *resolved = NULL;
  if (!variant) {
    return NULL;
  }
  memcpy(variant, import_path, base_len);
  memcpy(variant + base_len, suffix, suffix_len + 1);
  candidate = join_paths(ctx->options->stdlib_directory, variant);
  free(variant);
  if (candidate) {
    resolved = resolve_candidate_path(candidate);
    free(candidate);
  }
  return resolved;
}

static char *resolve_std_runtime_source(ImportContext *ctx,
                                        const char *import_path) {
  const char *prefix = "std/rt/";
  size_t prefix_len = strlen(prefix);
  char *in_stdlib;
  char *file;
  char *candidate;
  char *resolved = NULL;
  if (!ctx->options->runtime_directory ||
      strncmp(import_path, prefix, prefix_len) != 0 ||
      strchr(import_path + prefix_len, '/') != NULL) {
    return NULL;
  }
  in_stdlib = join_paths(ctx->options->stdlib_directory, import_path);
  resolved = in_stdlib ? resolve_candidate_path(in_stdlib) : NULL;
  free(in_stdlib);
  if (resolved) {
    return resolved;
  }
  file = malloc(strlen(import_path + prefix_len) + 8);
  if (!file) {
    return NULL;
  }
  sprintf(file, "%s.mettle", import_path + prefix_len);
  candidate = join_paths(ctx->options->runtime_directory, file);
  free(file);
  if (candidate) {
    resolved = resolve_candidate_path(candidate);
    free(candidate);
  }
  return resolved;
}

static char *resolve_std_board_variant(ImportContext *ctx,
                                       const char *import_path,
                                       const char *board) {
  char suffix[80];
  size_t i;
  if (!board || !board[0] ||
      (size_t)snprintf(suffix, sizeof(suffix), ".%s.mettle", board) >=
          sizeof(suffix)) {
    return NULL;
  }
  for (i = 0; suffix[i]; i++) {
    if (suffix[i] == '-') {
      suffix[i] = '_';
    }
  }
  return resolve_std_variant(ctx, import_path, suffix);
}

static char *resolve_std_platform_variant(ImportContext *ctx,
                                          const char *import_path) {
  char *resolved = NULL;
  if (path_has_extension(import_path)) {
    return NULL;
  }
  if (ctx->options->target_is_uefi) {
    resolved = resolve_std_variant(ctx, import_path, ".uefi.mettle");
    return resolved ? resolved : resolve_std_runtime_source(ctx, import_path);
  }
  if (ctx->options->target_is_bare) {
    resolved = resolve_std_board_variant(ctx, import_path,
                                         ctx->options->board);
    if (!resolved) {
      resolved = resolve_std_board_variant(ctx, import_path,
                                           ctx->options->board_chip);
    }
    if (resolved) {
      return resolved;
    }
    resolved = resolve_std_variant(ctx, import_path, ".bare.mettle");
    if (!resolved) {
      resolved = resolve_std_variant(ctx, import_path, ".riscv.mettle");
    }
    return resolved ? resolved : resolve_std_runtime_source(ctx, import_path);
  }
  if (ctx->options->target_riscv_linux_bits) {
    resolved = resolve_std_variant(ctx, import_path,
                                   ctx->options->target_riscv_linux_bits == 64
                                       ? ".riscv64.mettle"
                                       : ".riscv32.mettle");
    if (!resolved) {
      resolved = resolve_std_variant(ctx, import_path, ".nolibc.mettle");
    }
    if (!resolved) {
      resolved = resolve_std_variant(ctx, import_path, ".riscv.mettle");
    }
    if (!resolved) {
      resolved = resolve_std_runtime_source(ctx, import_path);
    }
    if (resolved) {
      return resolved;
    }
  }
  if (ctx->options->gpu_provider_metal) {
    resolved = resolve_std_variant(ctx, import_path, ".metal.mettle");
  }
  if (!resolved && ctx->options->target_is_macos) {
    resolved = resolve_std_variant(ctx, import_path, ".macos.mettle");
  }
  if (!resolved && ctx->options->target_is_elf) {
    resolved = resolve_std_variant(ctx, import_path, ".linux.mettle");
  }
  return resolved;
}

static char *resolve_import_path_uncached(ImportContext *ctx,
                                          const char *current_file_path,
                                          const char *import_path) {
  if (!import_path || import_path[0] == '\0') {
    return NULL;
  }

  if (is_absolute_path(import_path)) {
    return resolve_candidate_path(import_path);
  }

  if (ctx && ctx->options && ctx->options->stdlib_directory &&
      import_uses_std_namespace(import_path)) {
    char *variant = resolve_std_platform_variant(ctx, import_path);
    if (variant) {
      return variant;
    }

    char *std_candidate =
        join_paths(ctx->options->stdlib_directory, import_path);
    if (std_candidate) {
      char *resolved = resolve_candidate_path(std_candidate);
      free(std_candidate);
      if (resolved) {
        return resolved;
      }
    }
  }

  {
    char *dependency_candidate =
        resolve_dependency_import(ctx ? ctx->options : NULL,
                                  current_file_path, import_path, 0);
    if (dependency_candidate) {
      return dependency_candidate;
    }
  }

  char *current_dir = directory_from_file_path(current_file_path);
  if (current_dir) {
    char *local_candidate = join_paths(current_dir, import_path);
    if (local_candidate) {
      char *resolved = resolve_board_candidate(ctx ? ctx->options : NULL,
                                                local_candidate);
      free(local_candidate);
      free(current_dir);
      if (resolved) {
        return resolved;
      }
    } else {
      free(current_dir);
    }
  }

  if (ctx && ctx->options && ctx->options->import_directories) {
    for (size_t i = 0; i < ctx->options->import_directory_count; i++) {
      const char *include_dir = ctx->options->import_directories[i];
      if (!include_dir || include_dir[0] == '\0') {
        continue;
      }

      char *include_candidate = join_paths(include_dir, import_path);
      if (!include_candidate) {
        continue;
      }

      char *resolved = resolve_candidate_path(include_candidate);
      free(include_candidate);
      if (resolved) {
        return resolved;
      }
    }
  }

  {
    char *resolved = resolve_candidate_path(import_path);
    if (resolved) {
      return resolved;
    }
  }
  return resolve_dependency_import(ctx ? ctx->options : NULL,
                                   current_file_path, import_path, 1);
}

static char *read_file_content(const char *filename, size_t *length_out) {
  FILE *file = fopen(filename, "r");
  if (!file)
    return NULL;
  fseek(file, 0, SEEK_END);
  long size = ftell(file);
  if (size < 0) {
    fclose(file);
    return NULL;
  }
  fseek(file, 0, SEEK_SET);
  char *buffer = malloc(size + 1);
  if (!buffer) {
    fclose(file);
    return NULL;
  }
  size_t bytes_read = fread(buffer, 1, size, file);
  if (bytes_read < (size_t)size && ferror(file)) {
    free(buffer);
    fclose(file);
    return NULL;
  }
  buffer[bytes_read] = '\0';
  fclose(file);
  if (length_out) {
    *length_out = bytes_read;
  }
  return buffer;
}

static void stamp_source_locations(ASTNode *node, const char *filename) {
  if (!node || !filename) {
    return;
  }

  if (!node->location.filename) {
    node->location.filename = filename;
  }

  for (size_t i = 0; i < node->child_count; i++) {
    stamp_source_locations(node->children[i], filename);
  }
}

static int generates_declarations(const ASTNode *decl) {
  return decl && decl->type == AST_COMPTIME_FOR;
}

static void include_generating_declarations(const Program *program,
                                            int *include_flags) {
  for (size_t j = 0; j < program->declaration_count; j++) {
    if (generates_declarations(program->declarations[j]) ||
        entered_by_hardware(program->declarations[j])) {
      include_flags[j] = 1;
    }
  }
}

static int is_declaration_exported(ASTNode *decl) {
  if (!decl || !decl->data)
    return 0;

  if (decl->type == AST_FUNCTION_DECLARATION) {
    FunctionDeclaration *fd = (FunctionDeclaration *)decl->data;
    return fd->is_exported || fd->rewrite_role;
  }
  if (decl->type == AST_STRUCT_DECLARATION) {
    return ((StructDeclaration *)decl->data)->is_exported;
  }
  if (decl->type == AST_ENUM_DECLARATION) {
    return ((EnumDeclaration *)decl->data)->is_exported;
  }
  if (decl->type == AST_TYPE_DECLARATION) {
    return ((TypeDeclaration *)decl->data)->is_exported;
  }
  if (decl->type == AST_EFFECT_DECLARATION) {
    return ((EffectDeclaration *)decl->data)->is_exported;
  }
  if (decl->type == AST_TRAIT_DECLARATION) {
    return ((TraitDeclaration *)decl->data)->is_exported;
  }
  if (decl->type == AST_VAR_DECLARATION) {
    return ((VarDeclaration *)decl->data)->is_exported;
  }
  if (decl->type == AST_IMPL_DECLARATION) {
    return 1;
  }
  return 0;
}

static const char *get_declaration_name(ASTNode *decl) {
  if (!decl || !decl->data) {
    return NULL;
  }

  switch (decl->type) {
  case AST_FUNCTION_DECLARATION:
    return ((FunctionDeclaration *)decl->data)->name;
  case AST_STRUCT_DECLARATION:
    return ((StructDeclaration *)decl->data)->name;
  case AST_ENUM_DECLARATION:
    return ((EnumDeclaration *)decl->data)->name;
  case AST_TYPE_DECLARATION:
    return ((TypeDeclaration *)decl->data)->name;
  case AST_EFFECT_DECLARATION:
    return ((EffectDeclaration *)decl->data)->name;
  case AST_TRAIT_DECLARATION:
    return ((TraitDeclaration *)decl->data)->name;
  case AST_VAR_DECLARATION:
    return ((VarDeclaration *)decl->data)->name;
  default:
    return NULL;
  }
}

static int path_set_add(char ***paths, size_t *count, size_t *capacity,
                        const char *path);
static char *format_import_chain(ImportContext *ctx);

typedef struct {
  const char **keys;
  size_t *vals;
  size_t bucket_count;
} DeclNameMap;

static void decl_name_map_init(DeclNameMap *m, size_t expected_entries) {
  size_t cap = 16;
  while (cap < (expected_entries + 1) * 2) {
    cap *= 2;
  }
  m->keys = calloc(cap, sizeof(const char *));
  m->vals = calloc(cap, sizeof(size_t));
  m->bucket_count = (m->keys && m->vals) ? cap : 0;
  if (!m->keys || !m->vals) {
    free(m->keys);
    free(m->vals);
    m->keys = NULL;
    m->vals = NULL;
  }
}

static void decl_name_map_put(DeclNameMap *m, const char *key,
                              size_t decl_index) {
  if (m->bucket_count == 0 || !key) {
    return;
  }
  size_t mask = m->bucket_count - 1;
  size_t pos = mettle_fnv1a_hash(key) & mask;
  while (m->vals[pos] != 0) {
    if (strcmp(m->keys[pos], key) == 0) {
      return;
    }
    pos = (pos + 1) & mask;
  }
  m->keys[pos] = key;
  m->vals[pos] = decl_index + 1;
}

static int decl_name_map_get(const DeclNameMap *m, const char *key,
                             size_t *out_index) {
  if (m->bucket_count == 0 || !key) {
    return 0;
  }
  size_t mask = m->bucket_count - 1;
  size_t pos = mettle_fnv1a_hash(key) & mask;
  while (m->vals[pos] != 0) {
    if (strcmp(m->keys[pos], key) == 0) {
      *out_index = m->vals[pos] - 1;
      return 1;
    }
    pos = (pos + 1) & mask;
  }
  return 0;
}

static void decl_name_map_destroy(DeclNameMap *m) {
  free(m->keys);
  free(m->vals);
  m->keys = NULL;
  m->vals = NULL;
  m->bucket_count = 0;
}

static void collect_type_name_dependencies(const char *type_name,
                                           char ***names, size_t *count,
                                           size_t *capacity) {
  if (!type_name || !names || !count || !capacity) {
    return;
  }

  for (size_t i = 0; type_name[i] != '\0';) {
    if (!is_identifier_start_char(type_name[i])) {
      i++;
      continue;
    }

    size_t start = i;
    i++;
    while (is_identifier_char(type_name[i])) {
      i++;
    }

    char *name = duplicate_string_slice(type_name + start, i - start);
    if (name) {
      (void)path_set_add(names, count, capacity, name);
      free(name);
    }
  }
}

static void collect_assembly_identifiers(const char *assembly, char ***names,
                                         size_t *count, size_t *capacity) {
  size_t i = 0;

  if (!assembly) {
    return;
  }

  while (assembly[i] != '\0') {
    if (assembly[i] == '"' || assembly[i] == '\'') {
      char quote = assembly[i];
      i++;
      while (assembly[i] != '\0' && assembly[i] != quote) {
        if (assembly[i] == '\\' && assembly[i + 1] != '\0') {
          i++;
        }
        i++;
      }
      if (assembly[i] != '\0') {
        i++;
      }
      continue;
    }

    if (is_identifier_start_char(assembly[i])) {
      size_t start = i;
      size_t ident_len = 1;
      char *token = NULL;

      while (is_identifier_char(assembly[start + ident_len])) {
        ident_len++;
      }

      token = duplicate_string_slice(assembly + start, ident_len);
      if (token) {
        (void)path_set_add(names, count, capacity, token);
        free(token);
      }
      i = start + ident_len;
      continue;
    }

    i++;
  }
}

static void collect_dependency_names(ASTNode *node, char ***names,
                                     size_t *count, size_t *capacity);

static void collect_identifier_dependency(Identifier *id, char ***names,
                                          size_t *count, size_t *capacity) {
  if (!id || !id->name || id->name[0] == '\0') {
    return;
  }
  if (strpbrk(id->name, "*[(<.")) {
    collect_type_name_dependencies(id->name, names, count, capacity);
    return;
  }
  (void)path_set_add(names, count, capacity, id->name);
}

static void collect_call_dependency_names(CallExpression *call, char ***names,
                                          size_t *count, size_t *capacity) {
  if (!call) {
    return;
  }
  if (call->function_name && call->function_name[0] != '\0') {
    (void)path_set_add(names, count, capacity, call->function_name);
  }
  for (size_t i = 0; i < call->type_arg_count; i++) {
    collect_type_name_dependencies(call->type_args[i], names, count, capacity);
  }
  if (call->object) {
    collect_dependency_names(call->object, names, count, capacity);
  }
  for (size_t i = 0; i < call->argument_count; i++) {
    collect_dependency_names(call->arguments[i], names, count, capacity);
  }
}

static void collect_embedded_path_names(ASTNode *node, char ***names,
                                        size_t *count, size_t *capacity) {
  if (node->type == AST_IMPORT_STR) {
    collect_dependency_names(import_str_path(node), names, count, capacity);
  }
}

static void collect_dependency_names(ASTNode *node, char ***names,
                                     size_t *count, size_t *capacity) {
  if (!node || !names || !count || !capacity) {
    return;
  }

  switch (node->type) {
  case AST_PROGRAM: {
    Program *prog = (Program *)node->data;
    if (!prog) {
      return;
    }
    for (size_t i = 0; i < prog->declaration_count; i++) {
      collect_dependency_names(prog->declarations[i], names, count, capacity);
    }
    return;
  }
  case AST_VAR_DECLARATION: {
    VarDeclaration *var = (VarDeclaration *)node->data;
    if (var) {
      collect_type_name_dependencies(var->type_name, names, count, capacity);
      if (var->initializer) {
        collect_dependency_names(var->initializer, names, count, capacity);
      }
    }
    return;
  }
  case AST_IDENTIFIER:
    collect_identifier_dependency((Identifier *)node->data, names, count,
                                  capacity);
    return;
  case AST_LAMBDA_EXPRESSION:
  case AST_FUNCTION_DECLARATION:
  case AST_METHOD_DECLARATION:
  case AST_STRUCT_DECLARATION:
  case AST_ENUM_DECLARATION:
  case AST_TYPE_DECLARATION:
  case AST_EFFECT_DECLARATION:
  case AST_TRAIT_DECLARATION:
  case AST_IMPL_DECLARATION:
    collect_declaration_dependency_names(node, names, count, capacity);
    return;
  case AST_AGGREGATE_LITERAL: {
    AggregateLiteral *aggregate = (AggregateLiteral *)node->data;
    if (!aggregate) {
      return;
    }
    for (size_t i = 0; i < aggregate->element_count; i++) {
      collect_dependency_names(aggregate->elements[i], names, count, capacity);
    }
    if (aggregate->repeat_count) {
      collect_dependency_names(aggregate->repeat_count, names, count, capacity);
    }
    return;
  }
  case AST_FUNCTION_CALL:
    collect_call_dependency_names((CallExpression *)node->data, names, count,
                                  capacity);
    return;
  case AST_FUNC_PTR_CALL: {
    FuncPtrCall *call = (FuncPtrCall *)node->data;
    if (!call) {
      return;
    }
    if (call->function) {
      collect_dependency_names(call->function, names, count, capacity);
    }
    for (size_t i = 0; i < call->argument_count; i++) {
      collect_dependency_names(call->arguments[i], names, count, capacity);
    }
    return;
  }
  case AST_GPU_LAUNCH:
    for (size_t i = 0; i < node->child_count; i++) {
      collect_dependency_names(node->children[i], names, count, capacity);
    }
    return;
  case AST_ASSIGNMENT: {
    Assignment *assign = (Assignment *)node->data;
    if (!assign) {
      return;
    }
    if (assign->variable_name && assign->variable_name[0] != '\0') {
      (void)path_set_add(names, count, capacity, assign->variable_name);
    }
    if (assign->target) {
      collect_dependency_names(assign->target, names, count, capacity);
    }
    if (assign->value) {
      collect_dependency_names(assign->value, names, count, capacity);
    }
    return;
  }
  case AST_RETURN_STATEMENT:
    if (node->child_count > 0) {
      collect_dependency_names(node->children[0], names, count, capacity);
    }
    return;
  case AST_BINARY_EXPRESSION: {
    BinaryExpression *bin = (BinaryExpression *)node->data;
    if (bin) {
      collect_dependency_names(bin->left, names, count, capacity);
      collect_dependency_names(bin->right, names, count, capacity);
    }
    return;
  }
  case AST_UNARY_EXPRESSION: {
    UnaryExpression *un = (UnaryExpression *)node->data;
    if (un && un->operand) {
      collect_dependency_names(un->operand, names, count, capacity);
    }
    return;
  }
  case AST_MEMBER_ACCESS: {
    MemberAccess *member = (MemberAccess *)node->data;
    if (member && member->object) {
      collect_dependency_names(member->object, names, count, capacity);
    }
    return;
  }
  case AST_INDEX_EXPRESSION: {
    ArrayIndexExpression *idx = (ArrayIndexExpression *)node->data;
    if (idx) {
      collect_dependency_names(idx->array, names, count, capacity);
      collect_dependency_names(idx->index, names, count, capacity);
    }
    return;
  }
  case AST_NEW_EXPRESSION: {
    NewExpression *new_expr = (NewExpression *)node->data;
    if (new_expr) {
      collect_type_name_dependencies(new_expr->type_name, names, count,
                                     capacity);
      collect_dependency_names(new_expr->count, names, count, capacity);
      for (size_t e = 0; e < new_expr->extent_count; e++) {
        collect_dependency_names(new_expr->extents[e], names, count, capacity);
      }
    }
    return;
  }
  case AST_CAST_EXPRESSION: {
    CastExpression *cast = (CastExpression *)node->data;
    if (!cast) {
      return;
    }
    collect_type_name_dependencies(cast->type_name, names, count, capacity);
    collect_dependency_names(cast->operand, names, count, capacity);
    return;
  }
  case AST_IF_STATEMENT:
  case AST_WHILE_STATEMENT:
  case AST_FOR_STATEMENT:
  case AST_COMPTIME_FOR:
    for (size_t i = 0; i < node->child_count; i++) {
      collect_dependency_names(node->children[i], names, count, capacity);
    }
    return;
  case AST_SWITCH_STATEMENT: {
    SwitchStatement *sw = (SwitchStatement *)node->data;
    if (sw) {
      if (sw->expression) {
        collect_dependency_names(sw->expression, names, count, capacity);
      }
      for (size_t i = 0; i < sw->case_count; i++) {
        collect_dependency_names(sw->cases[i], names, count, capacity);
      }
    }
    return;
  }
  case AST_CASE_CLAUSE: {
    CaseClause *cc = (CaseClause *)node->data;
    if (cc) {
      if (cc->value) {
        collect_dependency_names(cc->value, names, count, capacity);
      }
      if (cc->value_high) {
        collect_dependency_names(cc->value_high, names, count, capacity);
      }
      if (cc->body) {
        collect_dependency_names(cc->body, names, count, capacity);
      }
    }
    return;
  }
  case AST_MATCH_STATEMENT: {
    MatchStatement *match = (MatchStatement *)node->data;
    if (!match) {
      return;
    }
    collect_dependency_names(match->expression, names, count, capacity);
    for (size_t i = 0; i < match->arm_count; i++) {
      if (match->arms[i].variant_name && !match->arms[i].is_default) {
        (void)path_set_add(names, count, capacity,
                           match->arms[i].variant_name);
      }
      collect_dependency_names(match->arms[i].body, names, count, capacity);
    }
    return;
  }
  case AST_VALUE_SCOPE: {
    ValueScope *value_scope = (ValueScope *)node->data;
    if (value_scope) {
      collect_dependency_names(value_scope->body, names, count, capacity);
    }
    return;
  }
  case AST_YIELD_STATEMENT: {
    YieldStatement *yield = (YieldStatement *)node->data;
    if (yield) {
      collect_dependency_names(yield->value, names, count, capacity);
    }
    return;
  }
  case AST_DEFER_STATEMENT:
  case AST_ERRDEFER_STATEMENT: {
    DeferStatement *defer = (DeferStatement *)node->data;
    if (defer) {
      collect_dependency_names(defer->statement, names, count, capacity);
    }
    return;
  }
  case AST_INLINE_ASM: {
    InlineAsm *asm_block = (InlineAsm *)node->data;
    if (asm_block && asm_block->assembly_code) {
      collect_assembly_identifiers(asm_block->assembly_code, names, count,
                                   capacity);
    }
    return;
  }
  default:
    collect_embedded_path_names(node, names, count, capacity);
    return;
  }
}

static void collect_declaration_dependency_names(ASTNode *node, char ***names,
                                                 size_t *count,
                                                 size_t *capacity) {
  switch (node->type) {
  case AST_LAMBDA_EXPRESSION:
  case AST_FUNCTION_DECLARATION:
  case AST_METHOD_DECLARATION: {
    FunctionDeclaration *func = (FunctionDeclaration *)node->data;
    if (!func) {
      return;
    }
    collect_type_name_dependencies(func->return_type, names, count, capacity);
    for (size_t i = 0; i < func->parameter_count; i++) {
      collect_type_name_dependencies(func->parameter_types[i], names, count,
                                     capacity);
    }
    for (size_t i = 0; i < func->type_param_count; i++) {
      if (func->type_param_traits) {
        collect_type_name_dependencies(func->type_param_traits[i], names,
                                       count, capacity);
      }
    }
    {
      char **clauses[4] = {func->effects_with, func->effects_forbids,
                           func->effects_requires, func->effects_provides};
      size_t counts[4] = {func->effects_with_count, func->effects_forbids_count,
                          func->effects_requires_count,
                          func->effects_provides_count};
      for (size_t c = 0; c < 4; c++) {
        for (size_t i = 0; i < counts[c]; i++) {
          if (clauses[c][i] && clauses[c][i][0] != '\0') {
            (void)path_set_add(names, count, capacity, clauses[c][i]);
          }
        }
      }
    }
    if (func->body) {
      collect_dependency_names(func->body, names, count, capacity);
    }
    return;
  }
  case AST_EFFECT_DECLARATION:
    return;
  case AST_STRUCT_DECLARATION: {
    StructDeclaration *strct = (StructDeclaration *)node->data;
    if (!strct) {
      return;
    }
    for (size_t i = 0; i < strct->field_count; i++) {
      collect_type_name_dependencies(strct->field_types[i], names, count,
                                     capacity);
    }
    for (size_t i = 0; i < strct->type_param_count; i++) {
      if (strct->type_param_traits) {
        collect_type_name_dependencies(strct->type_param_traits[i], names,
                                       count, capacity);
      }
    }
    for (size_t i = 0; i < strct->method_count; i++) {
      collect_dependency_names(strct->methods[i], names, count, capacity);
    }
    return;
  }
  case AST_TYPE_DECLARATION: {
    TypeDeclaration *td = (TypeDeclaration *)node->data;
    if (!td) {
      return;
    }
    collect_type_name_dependencies(td->base_type, names, count, capacity);
    if (td->predicate) {
      collect_dependency_names(td->predicate, names, count, capacity);
    }
    return;
  }
  case AST_ENUM_DECLARATION: {
    EnumDeclaration *enm = (EnumDeclaration *)node->data;
    if (!enm) {
      return;
    }
    for (size_t i = 0; i < enm->variant_count; i++) {
      collect_type_name_dependencies(enm->variants[i].payload_type, names,
                                     count, capacity);
      if (enm->variants[i].value) {
        collect_dependency_names(enm->variants[i].value, names, count,
                                 capacity);
      }
    }
    return;
  }
  case AST_TRAIT_DECLARATION: {
    TraitDeclaration *trait = (TraitDeclaration *)node->data;
    if (!trait) {
      return;
    }
    for (size_t i = 0; i < trait->method_count; i++) {
      collect_dependency_names(trait->methods[i], names, count, capacity);
    }
    return;
  }
  case AST_IMPL_DECLARATION: {
    ImplDeclaration *impl = (ImplDeclaration *)node->data;
    if (!impl) {
      return;
    }
    collect_type_name_dependencies(impl->trait_name, names, count, capacity);
    collect_type_name_dependencies(impl->for_type_name, names, count,
                                   capacity);
    for (size_t i = 0; i < impl->method_count; i++) {
      collect_dependency_names(impl->methods[i], names, count, capacity);
    }
    return;
  }
  default:
    return;
  }
}

static int expand_import_dependency_closure(Program *prog_data,
                                            int *include_flags,
                                            char ***required_names,
                                            size_t *required_count,
                                            size_t *required_capacity) {
  if (!prog_data || !include_flags || !required_names || !required_count ||
      !required_capacity) {
    return 0;
  }

  size_t decl_count = prog_data->declaration_count;
  DeclNameMap name_map;
  decl_name_map_init(&name_map, decl_count);
  if (decl_count > 0 && name_map.bucket_count == 0) {
    return 0;
  }

  size_t *worklist =
      malloc(decl_count ? decl_count * sizeof(size_t) : sizeof(size_t));
  size_t *next_same_name =
      malloc(decl_count ? decl_count * sizeof(size_t) : sizeof(size_t));
  if (!worklist || !next_same_name) {
    free(worklist);
    free(next_same_name);
    decl_name_map_destroy(&name_map);
    return 0;
  }

  for (size_t i = 0; i < decl_count; i++) {
    const char *name = get_declaration_name(prog_data->declarations[i]);
    size_t first = 0;
    next_same_name[i] = SIZE_MAX;
    if (!name) {
      continue;
    }
    if (decl_name_map_get(&name_map, name, &first)) {
      while (next_same_name[first] != SIZE_MAX) {
        first = next_same_name[first];
      }
      next_same_name[first] = i;
    } else {
      decl_name_map_put(&name_map, name, i);
    }
  }

  size_t worklist_len = 0;
  for (size_t i = 0; i < decl_count; i++) {
    if (include_flags[i]) {
      worklist[worklist_len++] = i;
    }
  }

  while (worklist_len > 0) {
    size_t decl_index = worklist[--worklist_len];
    size_t names_before = *required_count;
    size_t same = 0;

    if (decl_name_map_get(&name_map,
                          get_declaration_name(prog_data->declarations[decl_index]),
                          &same)) {
      for (; same != SIZE_MAX; same = next_same_name[same]) {
        if (!include_flags[same]) {
          include_flags[same] = 1;
          worklist[worklist_len++] = same;
        }
      }
    }

    collect_dependency_names(prog_data->declarations[decl_index],
                             required_names, required_count,
                             required_capacity);

    for (size_t n = names_before; n < *required_count; n++) {
      size_t target = 0;
      if (decl_name_map_get(&name_map, (*required_names)[n], &target)) {
        for (; target != SIZE_MAX; target = next_same_name[target]) {
          if (!include_flags[target]) {
            include_flags[target] = 1;
            worklist[worklist_len++] = target;
          }
        }
      }
      free((*required_names)[n]);
    }
    *required_count = names_before;
  }

  free(next_same_name);
  free(worklist);
  decl_name_map_destroy(&name_map);
  return 1;
}

static int find_declaration_index(Program *prog_data, const char *name,
                                  size_t *out_index) {
  if (!prog_data || !name) {
    return 0;
  }

  for (size_t i = 0; i < prog_data->declaration_count; i++) {
    const char *decl_name = get_declaration_name(prog_data->declarations[i]);
    if (decl_name && strcmp(decl_name, name) == 0) {
      if (out_index) {
        *out_index = i;
      }
      return 1;
    }
  }

  return 0;
}

static void report_selective_import_error(ImportContext *ctx,
                                          ASTNode *import_node,
                                          const char *module_name,
                                          const char *selected_name,
                                          const char *reason) {
  if (!ctx || !ctx->reporter || !import_node || !selected_name || !reason) {
    return;
  }

  char *chain = format_import_chain(ctx);
  char message[1024];
  snprintf(message, sizeof(message),
           "Could not import '%s' from '%s': %s (import chain: %s)",
           selected_name, module_name ? module_name : "<unknown>", reason,
           chain ? chain : "");
  error_reporter_add_error(ctx->reporter, ERROR_SEMANTIC,
                           import_node->location, message);
  free(chain);
}

static int path_set_contains(char **paths, size_t count, const char *path) {
  if (!paths || !path) {
    return 0;
  }

  for (size_t i = 0; i < count; i++) {
    if (strcmp(paths[i], path) == 0) {
      return 1;
    }
  }

  return 0;
}

static int path_set_add(char ***paths, size_t *count, size_t *capacity,
                        const char *path) {
  if (!paths || !count || !capacity || !path) {
    return -1;
  }

  if (path_set_contains(*paths, *count, path)) {
    return 0;
  }

  if (*count >= *capacity) {
    size_t new_capacity = *capacity == 0 ? 8 : *capacity * 2;
    char **new_paths = realloc(*paths, new_capacity * sizeof(char *));
    if (!new_paths) {
      return -1;
    }
    *paths = new_paths;
    *capacity = new_capacity;
  }

  (*paths)[*count] = strdup(path);
  if (!(*paths)[*count]) {
    return -1;
  }
  (*count)++;
  return 1;
}

static void path_set_remove(char **paths, size_t *count, const char *path) {
  if (!paths || !count || !path) {
    return;
  }

  for (size_t i = 0; i < *count; i++) {
    if (strcmp(paths[i], path) == 0) {
      free(paths[i]);
      if (i + 1 < *count) {
        memmove(&paths[i], &paths[i + 1], ((*count) - i - 1) * sizeof(char *));
      }
      (*count)--;
      return;
    }
  }
}

static int push_import_chain(ImportContext *ctx, const char *path) {
  if (!ctx || !path) {
    return 0;
  }

  if (ctx->chain_depth >= ctx->chain_capacity) {
    size_t new_capacity =
        ctx->chain_capacity == 0 ? 8 : ctx->chain_capacity * 2;
    char **new_chain =
        realloc(ctx->import_chain, new_capacity * sizeof(char *));
    if (!new_chain) {
      return 0;
    }
    ctx->import_chain = new_chain;
    ctx->chain_capacity = new_capacity;
  }

  ctx->import_chain[ctx->chain_depth] = strdup(path);
  if (!ctx->import_chain[ctx->chain_depth]) {
    return 0;
  }
  ctx->chain_depth++;
  return 1;
}

static void pop_import_chain(ImportContext *ctx) {
  if (ctx && ctx->chain_depth > 0) {
    ctx->chain_depth--;
    free(ctx->import_chain[ctx->chain_depth]);
    ctx->import_chain[ctx->chain_depth] = NULL;
  }
}

static char *format_import_chain(ImportContext *ctx) {
  if (!ctx || ctx->chain_depth == 0)
    return strdup("");

  size_t total_len = 0;
  for (size_t i = 0; i < ctx->chain_depth; i++) {
    total_len += strlen(ctx->import_chain[i]);
    if (i < ctx->chain_depth - 1)
      total_len += 4;
  }

  char *chain_str = malloc(total_len + 1);
  if (!chain_str)
    return strdup("");

  chain_str[0] = '\0';
  for (size_t i = 0; i < ctx->chain_depth; i++) {
    strcat(chain_str, ctx->import_chain[i]);
    if (i < ctx->chain_depth - 1) {
      strcat(chain_str, " -> ");
    }
  }

  return chain_str;
}

static void embed_import_str(ImportContext *ctx, ASTNode *node,
                             const char *current_file_path, int *had_error) {
  ImportStrExpression *import_str = (ImportStrExpression *)node->data;
  if (import_str->path) {
    return;
  }
  char *full_path =
      resolve_import_path(ctx, current_file_path, import_str->file_path);

  if (!full_path) {
    if (ctx->reporter) {
      char *chain = format_import_chain(ctx);
      char error_msg[1024];
      snprintf(error_msg, sizeof(error_msg),
               "Could not resolve embedded file '%s' (import chain: %s)",
               import_str->file_path, chain);
      error_reporter_add_error(ctx->reporter, ERROR_IO, node->location,
                               error_msg);
      free(chain);
    }
    *had_error = 1;
    return;
  }

  size_t source_length = 0;
  char *source = read_file_content(full_path, &source_length);
  if (!source) {
    if (ctx->reporter) {
      char *chain = format_import_chain(ctx);
      char error_msg[1024];
      snprintf(error_msg, sizeof(error_msg),
               "Could not read embedded file '%s' (import chain: %s)",
               import_str->file_path, chain);
      error_reporter_add_error(ctx->reporter, ERROR_IO, node->location,
                               error_msg);
      free(chain);
    }
    free(full_path);
    *had_error = 1;
    return;
  }

  free(full_path);

  StringLiteral *string_literal = calloc(1, sizeof(StringLiteral));
  if (!string_literal) {
    free(source);
    *had_error = 1;
    return;
  }

  free(import_str->file_path);
  free(import_str);

  string_literal->value = source;
  string_literal->length = source_length;

  node->type = AST_STRING_LITERAL;
  node->data = string_literal;
}

static void process_import_strs_in_node(ImportContext *ctx, ASTNode *node,
                                        const char *current_file_path,
                                        int *had_error) {
  if (!node)
    return;

  if (node->type == AST_IMPORT_STR) {
    embed_import_str(ctx, node, current_file_path, had_error);
    return;
  }

  switch (node->type) {
  case AST_PROGRAM: {
    Program *prog = (Program *)node->data;
    if (prog) {
      for (size_t i = 0; i < prog->declaration_count; i++) {
        process_import_strs_in_node(ctx, prog->declarations[i],
                                    current_file_path, had_error);
      }
    }
    break;
  }
  case AST_VAR_DECLARATION: {
    VarDeclaration *var = (VarDeclaration *)node->data;
    if (var && var->initializer) {
      process_import_strs_in_node(ctx, var->initializer, current_file_path,
                                  had_error);
    }
    break;
  }
  case AST_FUNCTION_DECLARATION:
  case AST_METHOD_DECLARATION: {
    FunctionDeclaration *func = (FunctionDeclaration *)node->data;
    if (func && func->body) {
      process_import_strs_in_node(ctx, func->body, current_file_path,
                                  had_error);
    }
    break;
  }
  case AST_STRUCT_DECLARATION: {
    StructDeclaration *strct = (StructDeclaration *)node->data;
    if (strct) {
      for (size_t i = 0; i < strct->method_count; i++) {
        process_import_strs_in_node(ctx, strct->methods[i], current_file_path,
                                    had_error);
      }
    }
    break;
  }
  case AST_ENUM_DECLARATION: {
    EnumDeclaration *enm = (EnumDeclaration *)node->data;
    if (enm) {
      for (size_t i = 0; i < enm->variant_count; i++) {
        if (enm->variants[i].value) {
          process_import_strs_in_node(ctx, enm->variants[i].value,
                                      current_file_path, had_error);
        }
      }
    }
    break;
  }
  case AST_TRAIT_DECLARATION: {
    TraitDeclaration *trait = (TraitDeclaration *)node->data;
    if (trait) {
      for (size_t i = 0; i < trait->method_count; i++) {
        process_import_strs_in_node(ctx, trait->methods[i], current_file_path,
                                    had_error);
      }
    }
    break;
  }
  case AST_IMPL_DECLARATION: {
    ImplDeclaration *impl = (ImplDeclaration *)node->data;
    if (impl) {
      for (size_t i = 0; i < impl->method_count; i++) {
        process_import_strs_in_node(ctx, impl->methods[i], current_file_path,
                                    had_error);
      }
    }
    break;
  }
  case AST_FUNCTION_CALL: {
    CallExpression *call = (CallExpression *)node->data;
    if (call) {
      if (call->object) {
        process_import_strs_in_node(ctx, call->object, current_file_path,
                                    had_error);
      }
      for (size_t i = 0; i < call->argument_count; i++) {
        process_import_strs_in_node(ctx, call->arguments[i], current_file_path,
                                    had_error);
      }
    }
    break;
  }
  case AST_FUNC_PTR_CALL: {
    FuncPtrCall *call = (FuncPtrCall *)node->data;
    if (call) {
      if (call->function) {
        process_import_strs_in_node(ctx, call->function, current_file_path,
                                    had_error);
      }
      for (size_t i = 0; i < call->argument_count; i++) {
        process_import_strs_in_node(ctx, call->arguments[i], current_file_path,
                                    had_error);
      }
    }
    break;
  }
  case AST_GPU_LAUNCH:
    for (size_t i = 0; i < node->child_count; i++) {
      process_import_strs_in_node(ctx, node->children[i], current_file_path,
                                  had_error);
    }
    break;
  case AST_ASSIGNMENT: {
    Assignment *assign = (Assignment *)node->data;
    if (assign) {
      if (assign->target) {
        process_import_strs_in_node(ctx, assign->target, current_file_path,
                                    had_error);
      }
      if (assign->value) {
        process_import_strs_in_node(ctx, assign->value, current_file_path,
                                    had_error);
      }
    }
    break;
  }
  case AST_RETURN_STATEMENT: {
    if (node->child_count > 0) {
      process_import_strs_in_node(ctx, node->children[0], current_file_path,
                                  had_error);
    }
    break;
  }
  case AST_BINARY_EXPRESSION: {
    BinaryExpression *bin = (BinaryExpression *)node->data;
    if (bin) {
      process_import_strs_in_node(ctx, bin->left, current_file_path, had_error);
      process_import_strs_in_node(ctx, bin->right, current_file_path,
                                  had_error);
    }
    break;
  }
  case AST_UNARY_EXPRESSION: {
    UnaryExpression *un = (UnaryExpression *)node->data;
    if (un && un->operand) {
      process_import_strs_in_node(ctx, un->operand, current_file_path,
                                  had_error);
    }
    break;
  }
  case AST_MEMBER_ACCESS: {
    MemberAccess *member = (MemberAccess *)node->data;
    if (member && member->object) {
      process_import_strs_in_node(ctx, member->object, current_file_path,
                                  had_error);
    }
    break;
  }
  case AST_INDEX_EXPRESSION: {
    ArrayIndexExpression *idx = (ArrayIndexExpression *)node->data;
    if (idx) {
      if (idx->array) {
        process_import_strs_in_node(ctx, idx->array, current_file_path,
                                    had_error);
      }
      if (idx->index) {
        process_import_strs_in_node(ctx, idx->index, current_file_path,
                                    had_error);
      }
    }
    break;
  }
  case AST_CAST_EXPRESSION: {
    CastExpression *cast = (CastExpression *)node->data;
    if (cast && cast->operand) {
      process_import_strs_in_node(ctx, cast->operand, current_file_path,
                                  had_error);
    }
    break;
  }
  case AST_IF_STATEMENT:
  case AST_WHILE_STATEMENT:
  case AST_FOR_STATEMENT:
  case AST_COMPTIME_FOR: {
    for (size_t i = 0; i < node->child_count; i++) {
      process_import_strs_in_node(ctx, node->children[i], current_file_path,
                                  had_error);
    }
    break;
  }
  case AST_SWITCH_STATEMENT: {
    SwitchStatement *sw = (SwitchStatement *)node->data;
    if (sw) {
      if (sw->expression) {
        process_import_strs_in_node(ctx, sw->expression, current_file_path,
                                    had_error);
      }
      for (size_t i = 0; i < sw->case_count; i++) {
        process_import_strs_in_node(ctx, sw->cases[i], current_file_path,
                                    had_error);
      }
    }
    break;
  }
  case AST_CASE_CLAUSE: {
    CaseClause *cc = (CaseClause *)node->data;
    if (cc) {
      if (cc->value) {
        process_import_strs_in_node(ctx, cc->value, current_file_path,
                                    had_error);
      }
      if (cc->value_high) {
        process_import_strs_in_node(ctx, cc->value_high, current_file_path,
                                    had_error);
      }
      if (cc->body) {
        process_import_strs_in_node(ctx, cc->body, current_file_path,
                                    had_error);
      }
    }
    break;
  }
  case AST_MATCH_STATEMENT: {
    MatchStatement *match = (MatchStatement *)node->data;
    if (match) {
      if (match->expression) {
        process_import_strs_in_node(ctx, match->expression, current_file_path,
                                    had_error);
      }
      for (size_t i = 0; i < match->arm_count; i++) {
        if (match->arms[i].body) {
          process_import_strs_in_node(ctx, match->arms[i].body,
                                      current_file_path, had_error);
        }
      }
    }
    break;
  }
  case AST_VALUE_SCOPE: {
    ValueScope *value_scope = (ValueScope *)node->data;
    if (value_scope && value_scope->body) {
      process_import_strs_in_node(ctx, value_scope->body, current_file_path,
                                  had_error);
    }
    break;
  }
  case AST_YIELD_STATEMENT: {
    YieldStatement *yield = (YieldStatement *)node->data;
    if (yield && yield->value) {
      process_import_strs_in_node(ctx, yield->value, current_file_path,
                                  had_error);
    }
    break;
  }
  case AST_DEFER_STATEMENT:
  case AST_ERRDEFER_STATEMENT: {
    DeferStatement *defer = (DeferStatement *)node->data;
    if (defer && defer->statement) {
      process_import_strs_in_node(ctx, defer->statement, current_file_path,
                                  had_error);
    }
    break;
  }
  default:
    break;
  }
}

static int import_platform_matches(const char *guard,
                                   const ImportResolverOptions *options) {
  int target_is_elf = options && options->target_is_elf;
  int target_is_macos = options && options->target_is_macos;
  int target_is_arm64 = options && options->target_is_arm64;
  if (!guard) {
    return 1;
  }
  /* a cpu guard holds on a board too, where the register width is known */
  if (strcmp(guard, "riscv64") == 0 || strcmp(guard, "riscv32") == 0) {
    int bits = options ? options->target_riscv_bits : 0;
    return bits == (strcmp(guard, "riscv64") == 0 ? 64 : 32);
  }
  if (options && options->target_riscv_bare) {
    return 0;
  }
  if (options && options->target_riscv_linux_bits &&
      strcmp(guard, "x86_64") == 0) {
    return 0;
  }
  if (strcmp(guard, "x86_64") == 0) {
    return !target_is_arm64;
  }
  if (strcmp(guard, "aarch64") == 0) {
    return target_is_arm64;
  }
  if (options && options->target_is_uefi) {
    return strcmp(guard, "uefi") == 0;
  }
  if (strcmp(guard, "uefi") == 0) {
    return 0;
  }
  if (strcmp(guard, "posix") == 0) {
    return target_is_elf;
  }
  if (strcmp(guard, "macos") == 0) {
    return target_is_macos;
  }
  if (strcmp(guard, "linux") == 0) {
    return target_is_elf && !target_is_macos;
  }
  return strcmp(guard, "windows") == 0 && !target_is_elf;
}

static void take_carried_rewrites(ImportContext *child,
                                  const ImportDeclaration *import_decl,
                                  NameRewrite **rewrites, size_t *count,
                                  size_t *capacity, int *had_error) {
  for (size_t r = 0;
       !import_decl->namespace_alias && r < child->carried_rewrite_count; r++) {
    if (import_decl->selected_count > 0 &&
        !import_selected_name(import_decl, child->carried_rewrites[r].old_name)) {
      continue;
    }
    if (!add_name_rewrite(rewrites, count, capacity,
                          child->carried_rewrites[r].old_name,
                          child->carried_rewrites[r].new_name)) {
      *had_error = 1;
    }
  }
  free_name_rewrites(child->carried_rewrites, child->carried_rewrite_count);
  child->carried_rewrites = NULL;
  child->carried_rewrite_count = 0;
}

/* a carried rename of a name the importer declares itself would rename the importer's own */
static size_t drop_declared_rewrites(const Program *prog, NameRewrite *rewrites,
                                     size_t count) {
  size_t kept = 0;
  for (size_t r = 0; r < count; r++) {
    int declared = 0;
    for (size_t j = 0; prog && !declared && j < prog->declaration_count; j++) {
      const char *name = get_declaration_name(prog->declarations[j]);
      declared = name && strcmp(name, rewrites[r].old_name) == 0;
    }
    if (declared) {
      free(rewrites[r].old_name);
      free(rewrites[r].new_name);
      continue;
    }
    rewrites[kept++] = rewrites[r];
  }
  return kept;
}

static void hand_rewrites_to_importer(ImportContext *ctx, int is_nested,
                                      NameRewrite *rewrites, size_t count) {
  if (!is_nested) {
    free_name_rewrites(rewrites, count);
    return;
  }
  free_name_rewrites(ctx->carried_rewrites, ctx->carried_rewrite_count);
  ctx->carried_rewrites = rewrites;
  ctx->carried_rewrite_count = count;
}

static int program_has_export(ASTNode *program) {
  Program *source_prog = (Program *)program->data;
  for (size_t j = 0; source_prog && j < source_prog->declaration_count; j++) {
    if (is_declaration_exported(source_prog->declarations[j])) {
      return 1;
    }
  }
  return 0;
}

static const char *selected_declaration_name(Program *imported_prog_data,
                                             const NameRewrite *rewrites,
                                             size_t rewrite_count,
                                             const char *selected_name) {
  const char *renamed =
      find_name_rewrite(rewrites, rewrite_count, selected_name);
  if (renamed &&
      !find_declaration_index(imported_prog_data, selected_name, NULL)) {
    return renamed;
  }
  return selected_name;
}

static ASTNode *process_imports_recursive(ImportContext *ctx, ASTNode *program,
                                          const char *current_file_path,
                                          int *had_error, int is_nested) {
  if (!program || program->type != AST_PROGRAM)
    return program;
  Program *prog_data = (Program *)program->data;

  ASTNode **new_declarations = NULL;
  size_t new_declaration_count = 0;
  size_t new_capacity = 0;
  NamespaceBinding *namespace_bindings = NULL;
  size_t namespace_binding_count = 0;
  size_t namespace_binding_capacity = 0;
  NameRewrite *importer_rewrites = NULL;
  size_t importer_rewrite_count = 0;
  size_t importer_rewrite_capacity = 0;

#define ADD_DECL(decl_node)                                                  \
  do {                                                                         \
    if (new_declaration_count >= new_capacity) {                               \
      size_t grown_capacity = new_capacity == 0 ? 16 : new_capacity * 2;       \
      ASTNode **grown =                                                        \
          realloc(new_declarations, grown_capacity * sizeof(ASTNode *));       \
      if (!grown) {                                                            \
        *had_error = 1;                                                        \
        goto process_imports_cleanup;                                          \
      }                                                                        \
      new_capacity = grown_capacity;                                           \
      new_declarations = grown;                                                \
    }                                                                          \
    new_declarations[new_declaration_count++] = (decl_node);                   \
  } while (0)

  for (size_t i = 0; i < prog_data->declaration_count; i++) {
    ASTNode *decl = prog_data->declarations[i];
    if (decl->type == AST_IMPORT) {
      ImportDeclaration *import_decl = (ImportDeclaration *)decl->data;

      if (!import_platform_matches(import_decl->platform_guard,
                                   ctx ? ctx->options : NULL)) {
        ast_destroy_node(decl);
        continue;
      }

      char *full_path =
          resolve_import_path(ctx, current_file_path, import_decl->module_name);

      if (!full_path) {
        if (ctx->reporter) {
          char *chain = format_import_chain(ctx);
          char error_msg[1024];
          size_t name_length = strlen(import_decl->module_name);
          int tuning = name_length > 5 &&
                       strcmp(import_decl->module_name + name_length - 5,
                              ".tune") == 0;
          snprintf(error_msg, sizeof(error_msg),
                   "Could not resolve imported file '%s' (import chain: %s)%s",
                   import_decl->module_name, chain,
                   tuning ? "; a tuning file is written by 'mettle tune "
                            "<module> --space <TABLE> --key <column>' and "
                            "checked in"
                          : "");
          error_reporter_add_error(ctx->reporter, ERROR_IO, decl->location,
                                   error_msg);
          free(chain);
        }
        ast_destroy_node(decl);
        *had_error = 1;
        continue;
      }

      record_import_link(current_file_path, full_path, import_decl);

      if (path_set_contains(ctx->active_files, ctx->active_count, full_path)) {
        if (ctx->reporter) {
          char *chain = format_import_chain(ctx);
          char error_msg[1024];
          snprintf(error_msg, sizeof(error_msg),
                   "Circular import of '%s' (import chain: %s -> %s)",
                   import_decl->module_name, chain, import_decl->module_name);
          error_reporter_add_warning(ctx->reporter, ERROR_IO, decl->location,
                                     error_msg);
          free(chain);
        }
        free(full_path);
        ast_destroy_node(decl);
        continue;
      }

      int reimport_private = 0;
      if (!import_decl->namespace_alias && import_decl->selected_count == 0 &&
          path_set_contains(ctx->resolved_files, ctx->resolved_count,
                            full_path)) {
        if (!path_set_contains(g_privatized_modules, g_privatized_module_count,
                               full_path)) {
          note_skipped_import(full_path);
          free(full_path);
          ast_destroy_node(decl);
          continue;
        }
        reimport_private = 1;
      }

      int add_active_status = path_set_add(&ctx->active_files, &ctx->active_count,
                                           &ctx->active_capacity, full_path);
      if (add_active_status < 0) {
        if (ctx->reporter) {
          error_reporter_add_error(
              ctx->reporter, ERROR_INTERNAL, decl->location,
              "Failed to track active imports (out of memory)");
        }
        free(full_path);
        ast_destroy_node(decl);
        *had_error = 1;
        continue;
      }

      if (!push_import_chain(ctx, import_decl->module_name)) {
        path_set_remove(ctx->active_files, &ctx->active_count, full_path);
        free(full_path);
        ast_destroy_node(decl);
        *had_error = 1;
        continue;
      }

      char *source = read_file_content(full_path, NULL);
      if (!source) {
        if (ctx->reporter) {
          char *chain = format_import_chain(ctx);
          char error_msg[1024];
          snprintf(error_msg, sizeof(error_msg),
                   "Could not read imported file '%s' (import chain: %s)",
                   import_decl->module_name, chain);
          error_reporter_add_error(ctx->reporter, ERROR_IO, decl->location,
                                   error_msg);
          free(chain);
        }
        path_set_remove(ctx->active_files, &ctx->active_count, full_path);
        pop_import_chain(ctx);
        free(full_path);
        ast_destroy_node(decl);
        *had_error = 1;
        continue;
      }

      const char *previous_reporter_filename =
          error_reporter_current_filename(ctx->reporter);
      const char *previous_reporter_source =
          error_reporter_current_source_code(ctx->reporter);
      if (ctx->reporter &&
          !error_reporter_set_source_context(ctx->reporter, full_path,
                                             source)) {
        error_reporter_add_error(ctx->reporter, ERROR_INTERNAL, decl->location,
                                 "Failed to register imported source file");
        path_set_remove(ctx->active_files, &ctx->active_count, full_path);
        pop_import_chain(ctx);
        free(full_path);
        free(source);
        ast_destroy_node(decl);
        *had_error = 1;
        continue;
      }
      mettle_compiler_ctx_set_current_filename(full_path);
      module_name_registry_record(full_path, import_decl->module_name);

      size_t parse_error_count_before =
          ctx->reporter ? (size_t)error_reporter_get_error_count(ctx->reporter)
                        : 0;
      Lexer *lexer = lexer_create(source);
      Parser *parser = parser_create_with_error_reporter(lexer, ctx->reporter);
      ASTNode *imported_program = parser_parse_program(parser);

      int import_succeeded = 0;
      if (parser->had_error || !imported_program) {
        if (ctx->reporter &&
            (size_t)error_reporter_get_error_count(ctx->reporter) ==
                parse_error_count_before) {
          char *chain = format_import_chain(ctx);
          char error_msg[1024];
          snprintf(error_msg, sizeof(error_msg),
                   "Parse error in imported file '%s' (import chain: %s)",
                   import_decl->module_name, chain);
          SourceLocation fallback_location = source_location_create(1, 1);
          fallback_location.filename = parser ? parser->source_filename : full_path;
          error_reporter_add_error(ctx->reporter, ERROR_SYNTAX,
                                   fallback_location, error_msg);
          free(chain);
        }
        *had_error = 1;
        if (imported_program) {
          ast_destroy_node(imported_program);
        }
      } else {
        ImportContext child_ctx;
        ImportContext *import_ctx = ctx;
        int using_child_ctx = 0;
        stamp_source_locations(imported_program, parser->source_filename);

        if (import_decl->namespace_alias) {
          if (!import_context_init_child(&child_ctx, ctx)) {
            if (ctx->reporter) {
              error_reporter_add_error(
                  ctx->reporter, ERROR_INTERNAL, decl->location,
                  "Failed to initialize namespaced import context");
            }
            *had_error = 1;
            ast_destroy_node(imported_program);
            imported_program = NULL;
          } else {
            import_ctx = &child_ctx;
            using_child_ctx = 1;
          }
        }

        import_succeeded = imported_program != NULL;
        int source_has_export = 0;
        size_t skipped_before = g_skipped_import_count;
        if (imported_program) {
          Program *source_prog = (Program *)imported_program->data;
          source_has_export = program_has_export(imported_program);
          record_module_origins(source_prog, full_path, source_has_export);
          imported_program = process_imports_recursive(import_ctx,
                                                       imported_program,
                                                       full_path, had_error, 1);
          take_carried_rewrites(import_ctx, import_decl, &importer_rewrites,
                                &importer_rewrite_count,
                                &importer_rewrite_capacity, had_error);
          process_import_strs_in_node(import_ctx, imported_program, full_path,
                                      had_error);
        }

        if (imported_program) {
          Program *imported_prog_data = (Program *)imported_program->data;
          int has_any_export = 0;
          int include_all = 0;
          int *include_flags = NULL;
          char **required_names = NULL;
          size_t required_count = 0;
          size_t required_capacity = 0;
          NameRewrite *name_rewrites = NULL;
          size_t name_rewrite_count = 0;
          size_t name_rewrite_capacity = 0;

          has_any_export = source_has_export;

          if (import_decl->selected_count > 0) {
            include_flags =
                calloc(imported_prog_data->declaration_count, sizeof(int));
            if (!include_flags) {
              *had_error = 1;
              import_succeeded = 0;
              if (ctx->reporter) {
                error_reporter_add_error(
                    ctx->reporter, ERROR_INTERNAL, decl->location,
                    "Failed to process selective import (out of memory)");
              }
            } else {
              for (size_t s = 0; s < import_decl->selected_count; s++) {
                const char *selected_name = import_decl->selected_names[s];
                const char *declared_name = selected_declaration_name(
                    imported_prog_data, importer_rewrites,
                    importer_rewrite_count, selected_name);
                size_t selected_index = 0;

                if (!find_declaration_index(imported_prog_data, declared_name,
                                            &selected_index)) {
                  if (skipped_import_declares(skipped_before, selected_name)) {
                    continue;
                  }
                  report_selective_import_error(
                      ctx, decl, import_decl->module_name, selected_name,
                      "no top-level declaration with that name exists");
                  *had_error = 1;
                  import_succeeded = 0;
                  continue;
                }

                if (has_any_export &&
                    !is_declaration_exported(
                        imported_prog_data->declarations[selected_index])) {
                  report_selective_import_error(
                      ctx, decl, import_decl->module_name, selected_name,
                      "the declaration is not exported by that module");
                  *had_error = 1;
                  import_succeeded = 0;
                  continue;
                }

                if (path_set_add(&required_names, &required_count,
                                 &required_capacity, declared_name) < 0) {
                  if (ctx->reporter) {
                    error_reporter_add_error(
                        ctx->reporter, ERROR_INTERNAL, decl->location,
                        "Failed to process selective import (out of memory)");
                  }
                  *had_error = 1;
                  import_succeeded = 0;
                  break;
                }

                include_flags[selected_index] = 1;
              }

              include_generating_declarations(imported_prog_data,
                                              include_flags);

              if (import_succeeded &&
                  !expand_import_dependency_closure(
                      imported_prog_data, include_flags, &required_names,
                      &required_count, &required_capacity)) {
                if (ctx->reporter) {
                  error_reporter_add_error(
                      ctx->reporter, ERROR_INTERNAL, decl->location,
                      "Failed to process selective import dependencies");
                }
                *had_error = 1;
                import_succeeded = 0;
              }
            }
          } else {
            if (has_any_export) {
              include_flags =
                  calloc(imported_prog_data->declaration_count, sizeof(int));
              if (!include_flags) {
                include_all = 1;
                *had_error = 1;
                if (ctx->reporter) {
                  error_reporter_add_error(
                      ctx->reporter, ERROR_INTERNAL, decl->location,
                      "Failed to process exports (out of memory)");
                }
              } else {
                for (size_t j = 0; j < imported_prog_data->declaration_count;
                     j++) {
                  include_flags[j] = is_declaration_exported(
                      imported_prog_data->declarations[j]);
                }
                include_generating_declarations(imported_prog_data,
                                                include_flags);
                if (!expand_import_dependency_closure(
                        imported_prog_data, include_flags, &required_names,
                        &required_count, &required_capacity)) {
                  include_all = 1;
                  *had_error = 1;
                  if (ctx->reporter) {
                    error_reporter_add_error(
                        ctx->reporter, ERROR_INTERNAL, decl->location,
                        "Failed to process exports (out of memory)");
                  }
                }
              }
            } else {
              include_all = 1;
            }
          }

          if (import_succeeded && !import_decl->namespace_alias &&
              (import_decl->selected_count > 0 || has_any_export ||
               reimport_private)) {
            NameRewrite *private_rewrites = NULL;
            size_t private_rewrite_count = 0;
            size_t private_rewrite_capacity = 0;

            for (size_t j = 0; j < imported_prog_data->declaration_count; j++) {
              ASTNode *candidate = imported_prog_data->declarations[j];
              const char *candidate_name = get_declaration_name(candidate);
              const char *origin = declaration_origin_path(candidate, full_path);
              if (!candidate_name ||
                  (!reimport_private &&
                   declaration_is_public_for_import(import_decl, candidate,
                                                    has_any_export))) {
                continue;
              }

              if (strcmp(origin, full_path) != 0 &&
                  strncmp(candidate_name, "__import_", 9) != 0) {
                path_set_add(&g_privatized_modules, &g_privatized_module_count,
                             &g_privatized_module_capacity, origin);
              }

              if (!collect_private_dependency_rewrites(
                      &private_rewrites, &private_rewrite_count,
                      &private_rewrite_capacity, candidate, origin)) {
                if (ctx->reporter) {
                  error_reporter_add_error(
                      ctx->reporter, ERROR_INTERNAL, decl->location,
                      "Failed to isolate private import dependencies");
                }
                *had_error = 1;
                import_succeeded = 0;
                break;
              }
            }

            for (size_t r = 0; reimport_private && r < private_rewrite_count;
                 r++) {
              if (!add_name_rewrite(&importer_rewrites, &importer_rewrite_count,
                                    &importer_rewrite_capacity,
                                    private_rewrites[r].old_name,
                                    private_rewrites[r].new_name)) {
                *had_error = 1;
                import_succeeded = 0;
                break;
              }
            }

            if (import_succeeded && private_rewrite_count > 0 &&
                !rename_program(imported_program, private_rewrites,
                                private_rewrite_count)) {
              if (ctx->reporter) {
                error_reporter_add_error(
                    ctx->reporter, ERROR_INTERNAL, decl->location,
                    "Failed to rewrite private import dependencies");
              }
              *had_error = 1;
              import_succeeded = 0;
            }

            free_name_rewrites(private_rewrites, private_rewrite_count);
          }

          if (import_succeeded && import_decl->namespace_alias) {
            const NamespaceBinding *bound = find_namespace_binding_const(
                namespace_bindings, namespace_binding_count,
                import_decl->namespace_alias);
            const char *prefix =
                bound && bound->prefix
                    ? bound->prefix
                    : alias_prefix(import_decl->namespace_alias, full_path);
            for (size_t j = 0; j < imported_prog_data->declaration_count; j++) {
              if (!collect_namespaced_rewrites(
                      &name_rewrites, &name_rewrite_count,
                      &name_rewrite_capacity,
                      imported_prog_data->declarations[j], prefix)) {
                if (ctx->reporter) {
                  error_reporter_add_error(
                      ctx->reporter, ERROR_INTERNAL, decl->location,
                      "Failed to build namespaced import bindings");
                }
                *had_error = 1;
                import_succeeded = 0;
                break;
              }

              if ((!has_any_export ||
                   is_declaration_exported(
                       imported_prog_data->declarations[j])) &&
                  !add_namespace_members_for_declaration(
                      &namespace_bindings, &namespace_binding_count,
                      &namespace_binding_capacity,
                      imported_prog_data->declarations[j],
                      import_decl->namespace_alias)) {
                if (ctx->reporter) {
                  error_reporter_add_error(
                      ctx->reporter, ERROR_INTERNAL, decl->location,
                      "Failed to record namespace import member");
                }
                *had_error = 1;
                import_succeeded = 0;
                break;
              }
            }

            if (import_succeeded &&
                !rename_program(imported_program, name_rewrites,
                                name_rewrite_count)) {
              if (ctx->reporter) {
                error_reporter_add_error(
                    ctx->reporter, ERROR_INTERNAL, decl->location,
                    "Failed to rewrite namespaced import declarations");
              }
              *had_error = 1;
              import_succeeded = 0;
            }

            if (import_succeeded &&
                !add_namespace_binding(&namespace_bindings,
                                       &namespace_binding_count,
                                       &namespace_binding_capacity,
                                       import_decl->namespace_alias)) {
              if (ctx->reporter) {
                error_reporter_add_error(
                    ctx->reporter, ERROR_INTERNAL, decl->location,
                    "Failed to record namespace alias");
              }
              *had_error = 1;
              import_succeeded = 0;
            }
            if (import_succeeded) {
              find_namespace_binding(namespace_bindings,
                                     namespace_binding_count,
                                     import_decl->namespace_alias)
                  ->prefix = prefix;
            }
          }

          size_t declarations_before_import = new_declaration_count;
          PublicNames *public_entry =
              public_names_entry(import_succeeded, import_decl, full_path);
          for (size_t j = 0; j < imported_prog_data->declaration_count; j++) {
            ASTNode *imp_decl = imported_prog_data->declarations[j];
            int include_decl = import_succeeded ? include_all : 0;
            if (import_succeeded && !include_decl && include_flags) {
              include_decl = include_flags[j];
            }
            if (import_succeeded && !include_decl &&
                get_declaration_name(imp_decl)) {
              imp_decl->check_only = 1;
              include_decl = 1;
            }

            if (include_decl &&
                declaration_private_copy_present(new_declarations,
                                                 declarations_before_import,
                                                 imp_decl)) {
              ast_destroy_node(imp_decl);
            } else if (include_decl) {
              note_public_name(public_entry, get_declaration_name(imp_decl));
              ADD_DECL(imp_decl);
            } else {
              ast_destroy_node(imp_decl);
            }
          }

          free_name_rewrites(name_rewrites, name_rewrite_count);
          if (required_names) {
            for (size_t j = 0; j < required_count; j++) {
              free(required_names[j]);
            }
            free(required_names);
          }
          free(include_flags);

          free(imported_prog_data->declarations);
          free(imported_prog_data);
          free(imported_program->children);
          free(imported_program);
        }

        if (using_child_ctx) {
          import_context_destroy(&child_ctx);
        }
      }

      parser_destroy(parser);
      lexer_destroy(lexer);
      if (ctx->reporter) {
        error_reporter_set_source_context(ctx->reporter,
                                          previous_reporter_filename,
                                          previous_reporter_source);
        mettle_compiler_ctx_set_current_filename(previous_reporter_filename);
      }
      free(source);
      path_set_remove(ctx->active_files, &ctx->active_count, full_path);
      if (import_succeeded && !import_decl->namespace_alias &&
          import_decl->selected_count == 0) {
        int add_resolved_status = path_set_add(
            &ctx->resolved_files, &ctx->resolved_count, &ctx->resolved_capacity,
            full_path);
        if (add_resolved_status < 0) {
          if (ctx->reporter) {
            error_reporter_add_error(
                ctx->reporter, ERROR_INTERNAL, decl->location,
                "Failed to track resolved imports (out of memory)");
          }
          *had_error = 1;
        }
      }
      pop_import_chain(ctx);
      free(full_path);

      ast_destroy_node(decl);

    } else {
      ADD_DECL(decl);
    }
  }

#undef ADD_DECL

process_imports_cleanup:
  free(prog_data->declarations);
  prog_data->declarations = new_declarations;
  prog_data->declaration_count = new_declaration_count;

  free(program->children);
  program->children = NULL;
  program->child_count = 0;
  program->child_capacity = 0;
  program->child_capacity_owner = NULL;
  if (new_declaration_count > 0) {
    program->children = malloc(new_declaration_count * sizeof(ASTNode *));
    if (!program->children) {
      *had_error = 1;
      program->child_count = 0;
      return program;
    }
    program->child_count = new_declaration_count;
    for (size_t i = 0; i < new_declaration_count; i++) {
      program->children[i] = new_declarations[i];
    }
  } else {
    program->children = NULL;
    program->child_count = 0;
  }

  if (namespace_binding_count > 0 &&
      !rewrite_program_names(program, NULL, 0, namespace_bindings,
                             namespace_binding_count, NULL, 0)) {
    *had_error = 1;
  }

  free_namespace_bindings(namespace_bindings, namespace_binding_count);

  importer_rewrite_count = drop_declared_rewrites(prog_data, importer_rewrites,
                                                  importer_rewrite_count);
  if (importer_rewrite_count > 0 &&
      !rename_program(program, importer_rewrites, importer_rewrite_count)) {
    *had_error = 1;
  }
  hand_rewrites_to_importer(ctx, is_nested, importer_rewrites,
                            importer_rewrite_count);

  return program;
}

void import_resolver_strip_check_only(ASTNode *program) {
  Program *prog = program ? (Program *)program->data : NULL;
  int *live = NULL;
  char **names = NULL;
  size_t name_count = 0;
  size_t name_capacity = 0;
  size_t kept = 0;
  int any = 0;

  if (!prog) {
    return;
  }
  for (size_t i = 0; i < prog->declaration_count && !any; i++) {
    any = prog->declarations[i] && prog->declarations[i]->check_only;
  }
  if (!any) {
    return;
  }
  live = calloc(prog->declaration_count, sizeof(int));
  if (!live) {
    return;
  }
  for (size_t i = 0; i < prog->declaration_count; i++) {
    live[i] = prog->declarations[i] && !prog->declarations[i]->check_only;
  }
  if (!expand_import_dependency_closure(prog, live, &names, &name_count,
                                        &name_capacity)) {
    free(live);
    return;
  }
  free(names);
  for (size_t i = 0; i < prog->declaration_count; i++) {
    if (live[i] || !prog->declarations[i]) {
      if (prog->declarations[i]) {
        prog->declarations[i]->check_only = 0;
      }
      prog->declarations[kept++] = prog->declarations[i];
    }
  }
  free(live);
  prog->declaration_count = kept;
  if (program->children) {
    for (size_t i = 0; i < kept; i++) {
      program->children[i] = prog->declarations[i];
    }
    program->child_count = kept;
  }
}

typedef struct {
  const char **from;
  const char **to;
  size_t count;
  size_t capacity;
} CopyNames;

typedef struct {
  ASTNode *node;
  const DeclOrigin *origin;
  size_t position;
} PlacedDecl;

static int copy_name_rank(const char *name, const char *source_name) {
  if (strcmp(name, source_name) == 0) {
    return 0;
  }
  return strstr(name, "__import_") ? 2 : 1;
}

static int copy_name_better(const char *candidate, const char *held,
                            const char *source_name) {
  int a = copy_name_rank(candidate, source_name);
  int b = copy_name_rank(held, source_name);
  return a != b ? a < b : strlen(candidate) < strlen(held);
}

static void copy_names_add(CopyNames *names, const char *from,
                           const char *to) {
  if (names->count == names->capacity) {
    size_t capacity = names->capacity ? names->capacity * 2 : 64;
    const char **grown_from =
        realloc((void *)names->from, capacity * sizeof(char *));
    const char **grown_to;
    if (!grown_from) {
      return;
    }
    names->from = grown_from;
    grown_to = realloc((void *)names->to, capacity * sizeof(char *));
    if (!grown_to) {
      return;
    }
    names->to = grown_to;
    names->capacity = capacity;
  }
  names->from[names->count] = from;
  names->to[names->count++] = to;
}

static const char *declaration_slot_name(ASTNode *decl, size_t slot) {
  EnumDeclaration *en;
  if (slot == 0) {
    return get_declaration_name(decl);
  }
  en = decl->type == AST_ENUM_DECLARATION ? (EnumDeclaration *)decl->data
                                          : NULL;
  return en && slot <= en->variant_count ? en->variants[slot - 1].bare_name
                                         : NULL;
}

static const char *declaration_slot_source(const PlacedDecl *placed,
                                           size_t slot) {
  if (slot == 0) {
    return placed->origin->source_name;
  }
  return ((EnumDeclaration *)placed->node->data)->variants[slot - 1].name;
}

static int names_are_taken(const DeclNameMap *taken, const char *name) {
  size_t unused = 0;
  return decl_name_map_get(taken, name, &unused);
}

static void settle_group_names(const PlacedDecl *copies, size_t count,
                               const DeclNameMap *captured, CopyNames *out) {
  for (size_t slot = 0;; slot++) {
    const char *best = NULL;
    const char *source = NULL;
    if (!declaration_slot_name(copies[0].node, slot)) {
      return;
    }
    source = declaration_slot_source(&copies[0], slot);
    for (size_t i = 0; source && i < count; i++) {
      const char *name = declaration_slot_name(copies[i].node, slot);
      if (name && !names_are_taken(captured, name) &&
          (!best || copy_name_better(name, best, source))) {
        best = name;
      }
    }
    for (size_t i = 0; best && i < count; i++) {
      const char *name = declaration_slot_name(copies[i].node, slot);
      if (name && strcmp(name, best) != 0) {
        copy_names_add(out, string_intern(name), string_intern(best));
      }
    }
  }
}

static int same_origin(const PlacedDecl *a, const PlacedDecl *b) {
  return a->origin->module == b->origin->module &&
         a->origin->index == b->origin->index;
}

static int placed_decl_order(const void *a, const void *b) {
  const PlacedDecl *x = (const PlacedDecl *)a;
  const PlacedDecl *y = (const PlacedDecl *)b;
  int module = x->origin->module == y->origin->module
                   ? 0
                   : strcmp(x->origin->module, y->origin->module);
  if (module != 0) {
    return module;
  }
  if (x->origin->index != y->origin->index) {
    return x->origin->index < y->origin->index ? -1 : 1;
  }
  return x->position < y->position ? -1 : x->position > y->position;
}

static size_t copies_at(const PlacedDecl *placed, size_t total, size_t at) {
  size_t end = at + 1;
  while (end < total && same_origin(&placed[at], &placed[end])) {
    end++;
  }
  return end - at;
}

static void settle_all_names(const PlacedDecl *placed, size_t total,
                             const DeclNameMap *captured, CopyNames *out) {
  out->count = 0;
  for (size_t at = 0; at < total; at += copies_at(placed, total, at)) {
    size_t copies = copies_at(placed, total, at);
    if (copies > 1) {
      settle_group_names(placed + at, copies, captured, out);
    }
  }
}

static void drop_repeated_copies(ASTNode *program, const PlacedDecl *placed,
                                 size_t total) {
  Program *prog = (Program *)program->data;
  size_t kept = 0;
  for (size_t at = 0; at < total; at += copies_at(placed, total, at)) {
    size_t copies = copies_at(placed, total, at);
    for (size_t i = at + 1; i < at + copies; i++) {
      placed[at].node->check_only =
          placed[at].node->check_only && placed[i].node->check_only;
    }
    for (size_t i = at + 1; i < at + copies; i++) {
      prog->declarations[placed[i].position] = NULL;
      ast_destroy_node(placed[i].node);
    }
  }
  for (size_t i = 0; i < prog->declaration_count; i++) {
    if (prog->declarations[i]) {
      prog->declarations[kept++] = prog->declarations[i];
    }
  }
  prog->declaration_count = kept;
  for (size_t i = 0; program->children && i < kept; i++) {
    program->children[i] = prog->declarations[i];
  }
  program->child_count = program->children ? kept : 0;
}

static int rewrite_copy_names(ASTNode *program, const CopyNames *names,
                              unsigned char *captured) {
  NameRewrite *rewrites = calloc(names->count + 1, sizeof(NameRewrite));
  int ok;
  if (!rewrites) {
    return 0;
  }
  for (size_t i = 0; i < names->count; i++) {
    rewrites[i].old_name = (char *)names->from[i];
    rewrites[i].new_name = (char *)names->to[i];
  }
  g_capture_probe = captured;
  ok = rename_program(program, rewrites, names->count);
  g_capture_probe = NULL;
  free(rewrites);
  return ok;
}

static int unify_placed_copies(ASTNode *program, const PlacedDecl *placed,
                               size_t total) {
  DeclNameMap captured_names = {0};
  CopyNames names = {0};
  unsigned char *captured;
  int ok = 1;
  settle_all_names(placed, total, &captured_names, &names);
  captured = calloc(names.count + 1, 1);
  if (captured && names.count > 0) {
    ok = rewrite_copy_names(program, &names, captured);
    decl_name_map_init(&captured_names, names.count);
    for (size_t i = 0; i < names.count; i++) {
      if (captured[i]) {
        decl_name_map_put(&captured_names, names.to[i], i);
      }
    }
    settle_all_names(placed, total, &captured_names, &names);
  }
  drop_repeated_copies(program, placed, total);
  ok = ok && rewrite_copy_names(program, &names, NULL);
  decl_name_map_destroy(&captured_names);
  free(captured);
  free((void *)names.from);
  free((void *)names.to);
  return ok;
}

static int unify_module_copies(ASTNode *program) {
  const Program *prog = (const Program *)program->data;
  PlacedDecl *placed =
      malloc((prog->declaration_count + 1) * sizeof(PlacedDecl));
  size_t total = 0;
  int repeated = 0;
  int ok = 1;
  if (!placed) {
    return 0;
  }
  for (size_t i = 0; i < prog->declaration_count; i++) {
    const DeclOrigin *origin = find_decl_origin(prog->declarations[i]);
    if (origin) {
      placed[total].node = prog->declarations[i];
      placed[total].origin = origin;
      placed[total++].position = i;
    }
  }
  qsort(placed, total, sizeof(PlacedDecl), placed_decl_order);
  for (size_t i = 1; i < total && !repeated; i++) {
    repeated = same_origin(&placed[i - 1], &placed[i]);
  }
  if (repeated) {
    ok = unify_placed_copies(program, placed, total);
  }
  free(placed);
  return ok;
}

static size_t type_base_length(const char *type_text) {
  size_t length = 0;
  while (is_identifier_char(type_text[length])) {
    length++;
  }
  return length;
}

static void record_method_names(const ASTNode *program) {
  const Program *prog = (const Program *)program->data;
  DeclNameMap types;
  decl_name_map_init(&types, prog->declaration_count);
  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    if (decl->type == AST_STRUCT_DECLARATION ||
        decl->type == AST_ENUM_DECLARATION ||
        decl->type == AST_TYPE_DECLARATION) {
      decl_name_map_put(&types, get_declaration_name(decl), i);
    }
  }
  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    const DeclOrigin *origin = find_decl_origin(decl);
    const FunctionDeclaration *fd =
        decl->type == AST_FUNCTION_DECLARATION
            ? (const FunctionDeclaration *)decl->data
            : NULL;
    const DeclOrigin *type_origin;
    MethodName *grown;
    char *base;
    char *expected;
    size_t at = 0;
    size_t source_length;
    if (!fd || !origin || !origin->source_name || fd->parameter_count == 0 ||
        !fd->parameter_types[0]) {
      continue;
    }
    base = duplicate_string_slice(fd->parameter_types[0],
                                  type_base_length(fd->parameter_types[0]));
    if (!base || !decl_name_map_get(&types, base, &at) ||
        !(type_origin = find_decl_origin(prog->declarations[at])) ||
        !type_origin->source_name) {
      free(base);
      continue;
    }
    source_length = strlen(type_origin->source_name);
    if (strncmp(origin->source_name, type_origin->source_name,
                source_length) != 0 ||
        origin->source_name[source_length] != '_') {
      free(base);
      continue;
    }
    expected = malloc(strlen(base) + strlen(origin->source_name) + 1);
    grown = expected && fd->name
                ? realloc(g_method_names,
                          (g_method_name_count + 1) * sizeof(MethodName))
                : NULL;
    if (grown) {
      g_method_names = grown;
      sprintf(expected, "%s%s", base, origin->source_name + source_length);
      if (strcmp(expected, fd->name) != 0) {
        MethodName *method = &g_method_names[g_method_name_count++];
        method->expected = string_intern(expected);
        method->actual = string_intern(fd->name);
        method->module = origin->module;
        method->source_name = origin->source_name;
        method->exported = origin->exported;
      }
    }
    free(expected);
    free(base);
  }
  decl_name_map_destroy(&types);
}

static size_t shown_slot(const ShownName *table, size_t slots, const char *name,
                         size_t length) {
  size_t at = rewrite_name_hash(name, length) & (slots - 1);
  while (table[at].name && !(strncmp(table[at].name, name, length) == 0 &&
                             table[at].name[length] == '\0')) {
    at = (at + 1) & (slots - 1);
  }
  return at;
}

static void remember_shown_name(const char *name, const char *shown) {
  if ((g_shown_count + 1) * 2 > g_shown_slots) {
    size_t slots = g_shown_slots ? g_shown_slots * 2 : 256;
    ShownName *grown = calloc(slots, sizeof(ShownName));
    if (!grown) {
      return;
    }
    for (size_t i = 0; i < g_shown_slots; i++) {
      if (g_shown_names[i].name) {
        grown[shown_slot(grown, slots, g_shown_names[i].name,
                         strlen(g_shown_names[i].name))] = g_shown_names[i];
      }
    }
    free(g_shown_names);
    g_shown_names = grown;
    g_shown_slots = slots;
  }
  size_t at = shown_slot(g_shown_names, g_shown_slots, name, strlen(name));
  g_shown_count += g_shown_names[at].name == NULL;
  g_shown_names[at].name = string_intern(name);
  g_shown_names[at].shown = string_intern(shown);
}

static const char *display_imported_name(const char *word, size_t length) {
  const char *renamed;
  char *copy;
  if (g_shown_slots) {
    size_t at = shown_slot(g_shown_names, g_shown_slots, word, length);
    if (g_shown_names[at].name) {
      return g_shown_names[at].shown;
    }
  }
  copy = duplicate_string_slice(word, length);
  renamed = copy ? overloads_written_name(copy) : NULL;
  if (copy && !renamed) {
    const char *written = type_written_name(copy);
    renamed = written != copy ? written : NULL;
  }
  free(copy);
  return renamed;
}

static void remember_alias_name(const char *name, const char *source) {
  size_t name_length = name ? strlen(name) : 0;
  size_t source_length = source ? strlen(source) : 0;
  char *shown;
  size_t used = 0;
  if (!name || !source || name_length <= source_length + 2 ||
      strcmp(name + name_length - source_length, source) != 0 ||
      strncmp(name + name_length - source_length - 2, "__", 2) != 0 ||
      strstr(name, "__import_")) {
    return;
  }
  shown = malloc(name_length + 1);
  if (!shown) {
    return;
  }
  for (size_t i = 0; i < name_length - source_length; i++) {
    if (name[i] == '_' && name[i + 1] == '_') {
      shown[used++] = '.';
      i++;
    } else {
      shown[used++] = name[i];
    }
  }
  memcpy(shown + used, source, source_length + 1);
  remember_shown_name(name, shown);
  free(shown);
}

static void remember_shown_names(const ASTNode *program) {
  const Program *prog = (const Program *)program->data;
  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    const DeclOrigin *origin = find_decl_origin(decl);
    if (!origin) {
      continue;
    }
    remember_alias_name(get_declaration_name(decl), origin->source_name);
    if (decl->type == AST_ENUM_DECLARATION) {
      const EnumDeclaration *en = (const EnumDeclaration *)decl->data;
      for (size_t v = 0; v < en->variant_count; v++) {
        remember_alias_name(en->variants[v].bare_name, en->variants[v].name);
      }
    }
  }
  error_reporter_set_name_display(display_imported_name);
}

static char **g_kept_resolved_files = NULL;
static size_t g_kept_resolved_count = 0;
static size_t g_kept_resolved_capacity = 0;
static ImportResolverOptions g_kept_options;

static int resolve_imports_keeping(ASTNode *program, const char *base_path,
                                   ErrorReporter *reporter,
                                   const ImportResolverOptions *options);

int resolve_imports_with_options(ASTNode *program, const char *base_path,
                                 ErrorReporter *reporter,
                                 const ImportResolverOptions *options) {
  if (!program || program->type != AST_PROGRAM)
    return 0;
  module_name_registry_reset();
  forget_import_identities();
  generic_forms_reset();
  overloads_reset();
  for (size_t i = 0; i < g_privatized_module_count; i++) {
    free(g_privatized_modules[i]);
  }
  g_privatized_module_count = 0;
  public_names_reset();
  for (size_t i = 0; i < g_kept_resolved_count; i++) {
    free(g_kept_resolved_files[i]);
  }
  g_kept_resolved_count = 0;
  memset(&g_kept_options, 0, sizeof(g_kept_options));
  if (options) {
    g_kept_options = *options;
  }
  return resolve_imports_keeping(program, base_path, reporter, options);
}

char *import_resolver_read_embedded(const char *from_file, const char *path,
                                    size_t *length_out) {
  ImportContext ctx;
  char *full_path;
  char *bytes;
  memset(&ctx, 0, sizeof(ctx));
  ctx.options = &g_kept_options;
  full_path = resolve_import_path(&ctx, from_file, path);
  bytes = full_path ? read_file_content(full_path, length_out) : NULL;
  free(full_path);
  return bytes;
}

int resolve_imports_of_generated(ASTNode *fragment, const char *base_path,
                                 ErrorReporter *reporter) {
  if (!fragment || fragment->type != AST_PROGRAM)
    return 0;
  return resolve_imports_keeping(fragment, base_path, reporter, &g_kept_options);
}

int resolve_imports_isolated(ASTNode *program, const char *base_path,
                             ErrorReporter *reporter) {
  char **held_files = g_kept_resolved_files;
  size_t held_count = g_kept_resolved_count;
  size_t held_capacity = g_kept_resolved_capacity;
  g_kept_resolved_files = NULL;
  g_kept_resolved_count = 0;
  g_kept_resolved_capacity = 0;
  int ok = resolve_imports_keeping(program, base_path, reporter, &g_kept_options);
  g_kept_resolved_files = held_files;
  g_kept_resolved_count = held_count;
  g_kept_resolved_capacity = held_capacity;
  return ok;
}

static int resolve_imports_keeping(ASTNode *program, const char *base_path,
                                   ErrorReporter *reporter,
                                   const ImportResolverOptions *options) {
  import_path_cache_reset();
  deps_walk_cache_reset();

  ImportContext ctx;
  ctx.resolved_files = g_kept_resolved_files;
  ctx.resolved_count = g_kept_resolved_count;
  ctx.resolved_capacity = g_kept_resolved_capacity;
  ctx.active_files = NULL;
  ctx.active_count = 0;
  ctx.active_capacity = 0;
  ctx.import_chain = NULL;
  ctx.chain_depth = 0;
  ctx.chain_capacity = 0;
  ctx.reporter = reporter;
  ctx.options = options;
  ctx.carried_rewrites = NULL;
  ctx.carried_rewrite_count = 0;

  char *abs_base = canonicalize_path(base_path);
  if (abs_base) {
    path_set_add(&ctx.active_files, &ctx.active_count, &ctx.active_capacity,
                 abs_base);
    free(abs_base);
  }

  const char *last_slash = strrchr(base_path, '/');
  const char *last_backslash = strrchr(base_path, '\\');
  const char *last_sep =
      (last_slash > last_backslash) ? last_slash : last_backslash;
  const char *base_name = last_sep ? last_sep + 1 : base_path;
  if (!push_import_chain(&ctx, base_name)) {
    g_kept_resolved_files = ctx.resolved_files;
    g_kept_resolved_count = ctx.resolved_count;
    g_kept_resolved_capacity = ctx.resolved_capacity;
    for (size_t i = 0; i < ctx.active_count; i++) {
      free(ctx.active_files[i]);
    }
    free(ctx.active_files);
    free(ctx.import_chain);
    import_path_cache_reset();
    deps_walk_cache_reset();
    return 0;
  }

  int had_error = 0;
  g_root_module = g_root_module ? g_root_module : string_intern(base_path);
  record_module_origins((const Program *)program->data, base_path, 0);
  process_imports_recursive(&ctx, program, base_path, &had_error, 0);
  process_import_strs_in_node(&ctx, program, base_path, &had_error);
  if (!had_error) {
    had_error = !unify_module_copies(program);
    record_method_names(program);
    remember_shown_names(program);
  }

  pop_import_chain(&ctx);
  g_kept_resolved_files = ctx.resolved_files;
  g_kept_resolved_count = ctx.resolved_count;
  g_kept_resolved_capacity = ctx.resolved_capacity;
  for (size_t i = 0; i < ctx.active_count; i++) {
    free(ctx.active_files[i]);
  }
  free(ctx.active_files);
  free(ctx.import_chain);

  import_path_cache_reset();
  deps_walk_cache_reset();

  return !had_error;
}

int resolve_imports(ASTNode *program, const char *base_path,
                    ErrorReporter *reporter) {
  ImportResolverOptions options = {0};
  return resolve_imports_with_options(program, base_path, reporter, &options);
}
