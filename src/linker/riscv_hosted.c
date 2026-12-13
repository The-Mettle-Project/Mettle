#include "linker/riscv_hosted.h"

#include "codegen/binary/riscv_ir.h"
#include "common.h"
#include "ir/ir_prune.h"
#include "linker/riscv_link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int mettle_file_exists(const char *path);

int riscv_hosted_is_object_path(const char *path) {
  size_t length = path ? strlen(path) : 0;
  return length > 2 && path[0] != '-' && strcmp(path + length - 2, ".o") == 0;
}

static int rh_is_archive_path(const char *path) {
  size_t length = path ? strlen(path) : 0;
  return length > 2 && path[0] != '-' && strcmp(path + length - 2, ".a") == 0;
}

static int rh_is_library_path(const char *path) {
  const char *base = mettle_path_base(path);
  const char *so;
  so = base ? strstr(base, ".so") : NULL;
  return so && path[0] != '-' && (so[3] == '\0' || so[3] == '.');
}

static int rh_refuse_argument(const char *argument, char *error,
                              size_t error_capacity) {
  if (error && error_capacity) {
    snprintf(error, error_capacity,
             "--link-arg '%s' is not an object file (.o), a static "
             "archive (.a) or a shared library (.so); a RISC-V Linux "
             "program is linked by Mettle from those three",
             argument);
  }
  return 0;
}

static int rh_check_arguments(const char *const *arguments, size_t count,
                              char *error, size_t error_capacity) {
  size_t i;
  for (i = 0; i < count; i++) {
    if (!riscv_hosted_is_object_path(arguments[i]) &&
        !rh_is_archive_path(arguments[i]) &&
        !rh_is_library_path(arguments[i])) {
      return rh_refuse_argument(arguments[i], error, error_capacity);
    }
  }
  return 1;
}

typedef struct {
  char **names;
  size_t count;
  size_t capacity;
} RhRoots;

static int rh_take(RhRoots *roots, char **names, size_t count) {
  size_t i;
  if (roots->count + count > roots->capacity) {
    size_t capacity = (roots->count + count) * 2 + 8;
    char **grown = realloc(roots->names, capacity * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    roots->names = grown;
    roots->capacity = capacity;
  }
  for (i = 0; i < count; i++) {
    roots->names[roots->count++] = names[i];
    names[i] = NULL;
  }
  return 1;
}

static int rh_collect_roots(RhRoots *roots, const char *const *arguments,
                            size_t count, char *error,
                            size_t error_capacity) {
  size_t i;
  for (i = 0; i < count; i++) {
    char **names = NULL;
    size_t found = 0;
    int ok;
    if (rh_is_archive_path(arguments[i])) {
      continue;
    }
    ok = rh_is_library_path(arguments[i])
             ? riscv_link_library_wants(arguments[i], &names, &found, error,
                                        error_capacity)
             : riscv_link_undefined_names(arguments[i], &names, &found, error,
                                          error_capacity);
    if (!ok) {
      return 0;
    }
    ok = rh_take(roots, names, found);
    riscv_link_free_names(names, found);
    if (!ok) {
      if (error && error_capacity) {
        snprintf(error, error_capacity, "out of memory reading '%s'",
                 arguments[i]);
      }
      return 0;
    }
  }
  return 1;
}

static const char *const rh_runtime_sources[] = {"std/rt/",
                                                 "runtime/string.mettle"};

void riscv_hosted_keep_runtime_apart(IRProgram *program) {
  size_t count = sizeof(rh_runtime_sources) / sizeof(rh_runtime_sources[0]);
  size_t i;
  size_t k;
  for (i = 0; program && i < program->function_count; i++) {
    IRFunction *fn = program->functions[i];
    const char *file = fn ? fn->location.filename : NULL;
    for (k = 0; file && k < count; k++) {
      if (strstr(file, rh_runtime_sources[k])) {
        fn->is_noinline = 1;
      }
    }
  }
}

static const char *rh_shared_root;

static int rh_is_runtime_file(const char *file) {
  size_t count = sizeof(rh_runtime_sources) / sizeof(rh_runtime_sources[0]);
  size_t k;
  for (k = 0; k < count; k++) {
    if (strstr(file, rh_runtime_sources[k])) {
      return 1;
    }
  }
  return 0;
}

void riscv_hosted_share_modules(IRProgram *program, const char *root) {
  size_t i;
  rh_shared_root = root;
  for (i = 0; root && program && i < program->module_symbol_count; i++) {
    IRModuleSymbol *symbol = &program->module_symbols[i];
    if (symbol->kind == IR_MODSYM_VARIABLE && !symbol->is_extern &&
        symbol->source_file && !rh_is_runtime_file(symbol->source_file) &&
        strcmp(symbol->source_file, root) != 0) {
      symbol->is_exported = 1;
    }
  }
}

static const char *const rh_heap_entries[][2] = {
    {"mettle_heap_alloc", "mettle_heap_alloc_locked"},
    {"mettle_heap_free", "mettle_heap_free_locked"},
    {"mettle_heap_zeroed", "mettle_heap_zeroed_locked"},
    {"mettle_heap_zeroed_aligned", "mettle_heap_zeroed_aligned_locked"},
    {"mettle_heap_calloc", "mettle_heap_calloc_locked"},
    {"mettle_heap_realloc", "mettle_heap_realloc_locked"}};

static const char *rh_locked_entry(const char *name) {
  size_t i;
  for (i = 0; name && i < sizeof(rh_heap_entries) / sizeof(rh_heap_entries[0]);
       i++) {
    if (strcmp(name, rh_heap_entries[i][0]) == 0) {
      return rh_heap_entries[i][1];
    }
  }
  return NULL;
}

static const char *rh_heap_link(const IRProgram *program, const char *name) {
  const IRModuleSymbol *symbol =
      name ? ir_program_lookup_symbol(program, name) : NULL;
  if (symbol && symbol->kind == IR_MODSYM_FUNCTION && symbol->is_extern &&
      symbol->link_name && symbol->link_name[0]) {
    return symbol->link_name;
  }
  return name;
}

static int rh_lock_name(const IRProgram *program, char **name) {
  const char *locked = rh_locked_entry(rh_heap_link(program, *name));
  char *copy;
  if (!locked) {
    return 1;
  }
  copy = mettle_strdup(locked);
  if (!copy) {
    return 0;
  }
  mettle_free_string(*name);
  *name = copy;
  return 1;
}

static int rh_lock_operand(const IRProgram *program, IROperand *operand) {
  return operand->kind != IR_OPERAND_SYMBOL ||
         rh_lock_name(program, &operand->name);
}

static int rh_lock_instruction(const IRProgram *program, IRInstruction *in) {
  size_t k;
  if (in->op == IR_OP_CALL && !rh_lock_name(program, &in->text)) {
    return 0;
  }
  if (!rh_lock_operand(program, &in->dest) ||
      !rh_lock_operand(program, &in->lhs) ||
      !rh_lock_operand(program, &in->rhs)) {
    return 0;
  }
  for (k = 0; k < in->argument_count; k++) {
    if (!rh_lock_operand(program, &in->arguments[k])) {
      return 0;
    }
  }
  return 1;
}

int riscv_hosted_reaches_thread(IRProgram *program, int *reached) {
  *reached = 0;
  return ir_prune_reaches(program, riscv_ir_call_aliases,
                          riscv_ir_call_only_aliases,
                          "mettle_linux_thread_spawn", reached);
}

int riscv_hosted_lock_heap(IRProgram *program) {
  int reached = 0;
  size_t i;
  size_t k;
  if (!ir_prune_reaches(program, riscv_ir_call_aliases,
                        riscv_ir_call_only_aliases,
                        "mettle_linux_thread_spawn", &reached)) {
    return 0;
  }
  for (i = 0; reached && i < program->function_count; i++) {
    IRFunction *fn = program->functions[i];
    if (!fn || (fn->name && strncmp(fn->name, "mettle_heap_", 12) == 0)) {
      continue;
    }
    for (k = 0; k < fn->instruction_count; k++) {
      if (!rh_lock_instruction(program, &fn->instructions[k])) {
        return 0;
      }
    }
  }
  return 1;
}

static const struct {
  long long number;
  size_t arguments;
  const char *routine;
} rh_rv32_calls[] = {{260, 5, "mettle_rv32_wait4"},
                     {62, 4, "mettle_rv32_lseek"},
                     {101, 3, "mettle_rv32_nanosleep"},
                     {222, 7, "mettle_rv32_mmap"},
                     {67, 5, "mettle_rv32_pread64"},
                     {68, 5, "mettle_rv32_pwrite64"},
                     {46, 3, "mettle_rv32_ftruncate"},
                     {80, 3, "mettle_rv32_fstat"},
                     {79, 5, "mettle_rv32_newfstatat"}};

static int rh_rename_flags(IRInstruction *in) {
  IROperand *grown =
      realloc(in->arguments, (in->argument_count + 1) * sizeof(IROperand));
  if (!grown) {
    return 0;
  }
  in->arguments = grown;
  in->arguments[in->argument_count++] = ir_operand_int(0);
  in->arguments[0].int_value = 276;
  return 1;
}

static int rh_rv32_call(IRInstruction *in) {
  size_t i;
  for (i = 0; i < sizeof(rh_rv32_calls) / sizeof(rh_rv32_calls[0]); i++) {
    if (rh_rv32_calls[i].number == in->arguments[0].int_value &&
        rh_rv32_calls[i].arguments == in->argument_count) {
      char *name = mettle_strdup(rh_rv32_calls[i].routine);
      if (!name) {
        return 0;
      }
      ir_operand_destroy(&in->arguments[0]);
      memmove(&in->arguments[0], &in->arguments[1],
              (in->argument_count - 1) * sizeof(IROperand));
      in->argument_count--;
      mettle_free_string(in->text);
      in->text = name;
      return 1;
    }
  }
  return 1;
}

int riscv_hosted_system_calls(IRProgram *program, int bits) {
  size_t i;
  size_t k;
  for (i = 0; program && i < program->function_count; i++) {
    IRFunction *fn = program->functions[i];
    if (fn && fn->name && strncmp(fn->name, "mettle_rv32_", 12) == 0) {
      continue;
    }
    for (k = 0; fn && k < fn->instruction_count; k++) {
      IRInstruction *in = &fn->instructions[k];
      if (in->op != IR_OP_CALL || !in->text ||
          strcmp(in->text, IR_SYSCALL_CALL_NAME) != 0 ||
          in->argument_count == 0 ||
          in->arguments[0].kind != IR_OPERAND_INT) {
        continue;
      }
      if (in->arguments[0].int_value == 38 && in->argument_count == 5) {
        if (!rh_rename_flags(in)) {
          return 0;
        }
      } else if (bits == 32 && !rh_rv32_call(in)) {
        return 0;
      }
    }
  }
  return 1;
}

static void rh_object_has_tls(const char *path, int *found) {
  char **names = NULL;
  size_t count = 0;
  size_t i;
  char error[256];
  if (rh_is_archive_path(path) ||
      !riscv_link_undefined_names(path, &names, &count, error,
                                  sizeof(error))) {
    return;
  }
  for (i = 0; i < count; i++) {
    if (strcmp(names[i], "mettle_linux_tls_entry") == 0) {
      *found = 1;
    }
  }
  riscv_link_free_names(names, count);
}

static int rh_is_named(const char *name, const char *base) {
  size_t length = name ? strlen(name) : 0;
  size_t want = strlen(base);
  if (!name) {
    return 0;
  }
  if (strcmp(name, base) == 0) {
    return 1;
  }
  return strncmp(name, "__import_", 9) == 0 && length > want + 9 &&
         name[length - want - 1] == '_' &&
         strcmp(name + length - want, base) == 0;
}

static int rh_rename_call(IRFunction *fn, const char *from, const char *to) {
  size_t k;
  int renamed = 0;
  for (k = 0; k < fn->instruction_count; k++) {
    IRInstruction *in = &fn->instructions[k];
    if (in->op == IR_OP_CALL && rh_is_named(in->text, from)) {
      char *copy = mettle_strdup(to);
      if (!copy) {
        return 0;
      }
      mettle_free_string(in->text);
      in->text = copy;
      renamed = 1;
    }
  }
  return renamed;
}

int riscv_hosted_needs_thread_locals(const char *const *link_arguments,
                                     size_t link_argument_count) {
  int found = 0;
  size_t i;
  for (i = 0; i < link_argument_count; i++) {
    rh_object_has_tls(link_arguments[i], &found);
  }
  return found;
}

int riscv_hosted_thread_locals(IRProgram *program,
                               const char *const *link_arguments,
                               size_t link_argument_count) {
  int found = riscv_hosted_needs_thread_locals(link_arguments,
                                               link_argument_count);
  size_t i;
  for (i = 0; found && i < program->function_count; i++) {
    IRFunction *fn = program->functions[i];
    if (!fn || !rh_is_named(fn->name, "mettle_linux_thread_spawn")) {
      continue;
    }
    if (!rh_rename_call(fn, "mettle_heap_zeroed", "mettle_linux_tls_record") ||
        !rh_rename_call(fn, "mettle_linux_threads_begin",
                        "mettle_linux_threads_begin_tls")) {
      return 0;
    }
  }
  return 1;
}

static RhRoots rh_narrow;
static RhRoots rh_c_pairs;

static void rh_c_clear(void) {
  riscv_link_free_names(rh_narrow.names, rh_narrow.count);
  riscv_link_free_names(rh_c_pairs.names, rh_c_pairs.count);
  memset(&rh_narrow, 0, sizeof(rh_narrow));
  memset(&rh_c_pairs, 0, sizeof(rh_c_pairs));
}

static int rh_wide_param(const IRModuleSymbol *s) {
  size_t i;
  for (i = 0; s->param_types && i < s->param_count; i++) {
    const MtlcType *t = s->param_types[i];
    if (t && mtlc_type_is_integer(t) && mtlc_type_size(t) == 8) {
      return 1;
    }
  }
  return 0;
}

static const IRModuleSymbol *rh_function(const IRProgram *program,
                                         const char *name) {
  const IRModuleSymbol *s =
      name ? ir_program_lookup_symbol(program, name) : NULL;
  return s && s->kind == IR_MODSYM_FUNCTION && !s->is_extern ? s : NULL;
}

int riscv_hosted_c_name_narrow(const char *name) {
  size_t i;
  for (i = 0; name && i < rh_narrow.count; i++) {
    if (strcmp(rh_narrow.names[i], name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int rh_c_pair(const IRProgram *program, int xlen, int threaded,
                     char **name) {
  char entry[256];
  const char *target = NULL;
  const char *locked;
  char *pair[2];
  snprintf(entry, sizeof(entry), "mettle_linux_c_%s", *name);
  if (xlen == 32 && rh_function(program, entry)) {
    target = entry;
  } else {
    target = riscv_ir_c_alias(*name);
  }
  if (!target || !rh_function(program, target)) {
    return 1;
  }
  locked = threaded ? rh_locked_entry(target) : NULL;
  if (locked && rh_function(program, locked)) {
    target = locked;
  }
  if (xlen == 32 && rh_wide_param(rh_function(program, target))) {
    return rh_take(&rh_narrow, name, 1);
  }
  pair[0] = *name;
  pair[1] = mettle_strdup(target);
  if (!pair[1] || !rh_take(&rh_c_pairs, pair, 2)) {
    free(pair[1]);
    return 0;
  }
  *name = NULL;
  return 1;
}

int riscv_hosted_c_names(const IRProgram *program, int xlen,
                         const char *const *link_arguments,
                         size_t link_argument_count, char *error,
                         size_t error_capacity) {
  RhRoots roots;
  int threaded = 0;
  size_t i;
  int ok;
  rh_c_clear();
  memset(&roots, 0, sizeof(roots));
  ok = ir_prune_reaches((IRProgram *)program, riscv_ir_call_aliases,
                        riscv_ir_call_only_aliases,
                        "mettle_linux_thread_spawn", &threaded) &&
       rh_check_arguments(link_arguments, link_argument_count, error,
                          error_capacity) &&
       rh_collect_roots(&roots, link_arguments, link_argument_count, error,
                        error_capacity);
  for (i = 0; ok && i < roots.count; i++) {
    ok = rh_c_pair(program, xlen, threaded, &roots.names[i]);
  }
  riscv_link_free_names(roots.names, roots.count);
  if (!ok && error && error_capacity && !error[0]) {
    snprintf(error, error_capacity, "out of memory");
  }
  return ok;
}

int riscv_hosted_write_object(const IRProgram *program, const char *path,
                              int xlen, int library, int pie,
                              int export_dynamic,
                              const char *const *link_arguments,
                              size_t link_argument_count, char *error,
                              size_t error_capacity) {
  RiscvObjectRequest request;
  RhRoots roots;
  int ok;
  memset(&request, 0, sizeof(request));
  memset(&roots, 0, sizeof(roots));
  request.library = library != 0;
  request.split = library == RISCV_HOSTED_SPLIT;
  request.export_all = export_dynamic;
  request.shared_root = rh_shared_root;
  request.c_names = (const char *const *)rh_c_pairs.names;
  request.c_name_count = rh_c_pairs.count / 2;
  request.runtime_sources = rh_runtime_sources;
  request.runtime_source_count =
      sizeof(rh_runtime_sources) / sizeof(rh_runtime_sources[0]);
  ok = library ||
       (rh_check_arguments(link_arguments, link_argument_count, error,
                           error_capacity) &&
        rh_collect_roots(&roots, link_arguments, link_argument_count, error,
                         error_capacity));
  if (ok && pie) {
    char *entry[1];
    entry[0] = mettle_strdup("mettle_linux_pie_entry");
    ok = entry[0] && rh_take(&roots, entry, 1);
    if (!ok) {
      free(entry[0]);
      if (error && error_capacity) {
        snprintf(error, error_capacity, "out of memory");
      }
    }
  }
  if (ok) {
    request.roots = (const char *const *)roots.names;
    request.root_count = roots.count;
    ok = riscv_ir_write_object(program, path, xlen, &request, error,
                               error_capacity);
  }
  riscv_link_free_names(roots.names, roots.count);
  return ok;
}

int riscv_hosted_link(const char *object, const char *executable,
                      const char *const *link_arguments,
                      size_t link_argument_count, uint64_t image_base,
                      int strip_symbols, int pie,
                      const RiscvHostedDynamic *dynamic, char *error,
                      size_t error_capacity) {
  RiscvLinkOptions options;
  const char **objects;
  size_t i;
  int ok;
  if (!rh_check_arguments(link_arguments, link_argument_count, error,
                          error_capacity)) {
    return 0;
  }
  objects = calloc(link_argument_count + 2, sizeof(*objects));
  if (!objects) {
    if (error && error_capacity) {
      snprintf(error, error_capacity, "out of memory");
    }
    return 0;
  }
  objects[0] = object;
  for (i = 0; i < link_argument_count; i++) {
    objects[i + 1] = link_arguments[i];
  }
  memset(&options, 0, sizeof(options));
  options.image_base = image_base;
  options.strip_symbols = strip_symbols;
  options.pie = pie;
  options.shared = dynamic && dynamic->shared;
  options.soname = dynamic ? dynamic->soname : NULL;
  options.export_dynamic = dynamic && dynamic->export_dynamic;
  options.interp = dynamic ? dynamic->interp : NULL;
  options.runpath = dynamic ? dynamic->runpath : NULL;
  options.entry = riscv_image_crash() ? "mettle_crash_start" : NULL;
  ok = riscv_link_executable(objects, link_argument_count + 1, executable,
                             &options, error, error_capacity);
  free(objects);
  return ok;
}

static char *rh_library_file(const char *dir, const char *file) {
  size_t length = strlen(dir) + strlen(file) + 2;
  char *path = malloc(length);
  if (!path) {
    return NULL;
  }
  snprintf(path, length, "%s/%s", dir, file);
  if (!mettle_file_exists(path)) {
    free(path);
    return NULL;
  }
  return path;
}

static char *rh_library_in(const char *const *dirs, size_t dir_count,
                           const char *file) {
  size_t i;
  for (i = 0; i < dir_count; i++) {
    char *path = rh_library_file(dirs[i], file);
    if (path) {
      return path;
    }
  }
  return NULL;
}

char *riscv_hosted_find_archive(const char *name, const char *const *dirs,
                                size_t dir_count, char *error,
                                size_t error_capacity) {
  char file[512];
  char *found;
  if (name[0] == ':') {
    snprintf(file, sizeof(file), "%s", name + 1);
  } else {
    snprintf(file, sizeof(file), "lib%s.a", name);
  }
  found = rh_library_in(dirs, dir_count, file);
  if (found || name[0] == ':') {
    if (!found && error && error_capacity) {
      snprintf(error, error_capacity, "-l%s: no file '%s' in the -L "
               "directories", name, file);
    }
    return found;
  }
  snprintf(file, sizeof(file), "lib%s.so", name);
  found = rh_library_in(dirs, dir_count, file);
  if (!found && error && error_capacity) {
    snprintf(error, error_capacity, "-l%s: no lib%s.a or lib%s.so in %s",
             name, name, name,
             dir_count ? "the -L directories" : "any directory; name one "
             "with -L");
  }
  return found;
}
