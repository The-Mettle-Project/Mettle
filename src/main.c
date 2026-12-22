#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "main.h"
#include "common.h"
#include "compiler/compiler_stack.h"
#include "compiler/function_jobs.h"
#include "parser/ast_dump.h"
#include "parser/ast_print.h"
#include "codegen/binary/startup.h"
#include "codegen/binary/mir_annotate.h"
#include "codegen/binary_emitter.h"
#include "codegen/binary/arm64_ir.h"
#include "codegen/binary/riscv.h"
#include "codegen/binary/riscv_core.h"
#include "codegen/binary/riscv_mir_objective.h"
#include "codegen/binary/riscv_pgo.h"
#include "codegen/binary/riscv_profile.h"
#include "codegen/binary/riscv_ir.h"
#include "codegen/binary/riscv_explain.h"
#include "codegen/binary/riscv_annotate.h"
#include "codegen/binary/riscv_facts.h"
#include "linker/riscv_export.h"
#include "linker/riscv_hosted.h"
#include "ir/ir_console.h"
#include "ir/ir_prune.h"
#include "ir/ir_soft_float.h"
#include "codegen/gpu_detect.h"
#include "codegen/ptx_emitter.h"
#include "codegen/spirv_emitter.h"
#include "codegen/msl_emitter.h"
#include "codegen/target.h"
#include "codegen/flat_emitter.h"
#include "linker/elf_image.h"
#include "linker/elf_shared.h"
#include "linker/live_patch.h"
#include "live_driver.h"
#include "linker/pe_emitter.h"
#include "string_intern.h"
#include "compiler/compiler_context.h"
#include "compiler/compiler_crash.h"
#include "compiler/compiler_self_profile.h"
#include "runtime/owned.h"
#include "runtime/verify_owned.h"
#include "ir/ir.h"
#include "ir/ir_bounds.h"
#include "ir/ir_lowering.h"
#include "ir/ir_optimize.h"
#include "ir/ir_explain_device.h"
#include "ir/ir_explain_memory.h"
#include "ir/ir_explain_ownership.h"
#include "ir/ir_profile.h"
#include "ir/ir_debug_hooks.h"
#include "semantic/import_resolver.h"
#include "semantic/rule_reflect.h"
#include "semantic/meta_stage.h"
#include "semantic/target_desc.h"
#include "semantic/board_desc.h"
#include "ir/ir_rules.h"
#include "ir/ir_deadline.h"
#include "ir/ir_opt_cost.h"
#include "docs_embed.h"
#include "ir/ir_leak_record.h"
#include "ir/ir_trace_record.h"
#include "semantic/machine_desc.h"
#include "isa/isa.h"
#include "semantic/ownership.h"
#include "ir/ir_effects.h"
#include "ir/ir_purity.h"
#include "ir/ir_twins.h"
#include "ir/ir_machine.h"
#include "pkg.h"
#include "translate/translate.h"
#include "run.h"
#include "explain/explain_command.h"
#include "tune.h"
#include "ir/ir_trace.h"
#include "ir/ir_explain_ledger.h"
#include "ir/ir_interp.h"
#include "ir/ir_explore.h"
#include "ir/ir_numerics_check.h"
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "codegen/binary/mir_prove.h"
#include "ir/ir_smt.h"
#include "ir/ir_theorem.h"
#include "proof/smt.h"
#if !defined(_WIN32) || defined(__MINGW32__)
#include <sys/time.h>
#endif
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <sys/stat.h>
__declspec(dllimport) unsigned long __stdcall GetFullPathNameA(
    const char *name, unsigned long length, char *buffer, char **file_part);
#if !defined(__MINGW32__)
typedef long long MettleQpcTicks;
__declspec(dllimport) int __stdcall QueryPerformanceFrequency(MettleQpcTicks *frequency);
__declspec(dllimport) int __stdcall QueryPerformanceCounter(MettleQpcTicks *counter);
#endif
#else
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#endif

#define METTLE_STRINGIFY_(x) #x
#define METTLE_STRINGIFY(x) METTLE_STRINGIFY_(x)
#ifndef METTLE_VERSION
#ifdef METTLE_VERSION_RAW
#define METTLE_VERSION METTLE_STRINGIFY(METTLE_VERSION_RAW)
#else
#define METTLE_VERSION "v0.18.0"
#endif
#endif

#define PROFILE_PHASE_READ_INPUT METTLE_COMPILER_PHASE_READ_INPUT
#define PROFILE_PHASE_LEXICAL_VALIDATION METTLE_COMPILER_PHASE_LEXICAL_VALIDATION
#define PROFILE_PHASE_INIT METTLE_COMPILER_PHASE_INIT
#define PROFILE_PHASE_PARSE METTLE_COMPILER_PHASE_PARSE
#define PROFILE_PHASE_PRELUDE METTLE_COMPILER_PHASE_PRELUDE
#define PROFILE_PHASE_IMPORTS METTLE_COMPILER_PHASE_IMPORTS
#define PROFILE_PHASE_MONOMORPHIZE METTLE_COMPILER_PHASE_MONOMORPHIZE
#define PROFILE_PHASE_TYPE_CHECK METTLE_COMPILER_PHASE_TYPE_CHECK
#define PROFILE_PHASE_IR_LOWERING METTLE_COMPILER_PHASE_IR_LOWERING
#define PROFILE_PHASE_MEMORY_ANALYSIS METTLE_COMPILER_PHASE_MEMORY_ANALYSIS
#define PROFILE_PHASE_IR_OPTIMIZATION METTLE_COMPILER_PHASE_IR_OPTIMIZATION
#define PROFILE_PHASE_IR_DUMP METTLE_COMPILER_PHASE_IR_DUMP
#define PROFILE_PHASE_CODEGEN METTLE_COMPILER_PHASE_CODEGEN
#define PROFILE_PHASE_WRITE_OUTPUT METTLE_COMPILER_PHASE_WRITE_OUTPUT
#define PROFILE_PHASE_DEBUG_INFO METTLE_COMPILER_PHASE_DEBUG_INFO
#define PROFILE_PHASE_CLEANUP METTLE_COMPILER_PHASE_CLEANUP
#define PROFILE_PHASE_COUNT METTLE_COMPILER_PHASE_COUNT
static int compile_targets_riscv(void);

static int explain_rule_code(const char *code, const char *path);

static int main_keep_machine_rule(const IRFunction *rule) {
  IRRuleKind kind = ir_rule_kind(rule);
  return kind == IR_RULE_OVER_MACHINE || kind == IR_RULE_OVER_TRACE;
}

static int program_declares_machine_rule(const ASTNode *program) {
  const Program *data;
  if (!program || program->type != AST_PROGRAM || !program->data) {
    return 0;
  }
  data = (const Program *)program->data;
  for (size_t i = 0; i < data->declaration_count; i++) {
    const ASTNode *decl = data->declarations[i];
    const FunctionDeclaration *fd;
    const char *type;
    const char *base;
    if (!decl || decl->type != AST_FUNCTION_DECLARATION || !decl->data) {
      continue;
    }
    fd = (const FunctionDeclaration *)decl->data;
    if (!fd->is_rule || fd->parameter_count != 1 || !fd->parameter_types ||
        !fd->parameter_types[0]) {
      continue;
    }
    type = fd->parameter_types[0];
    base = strrchr(type, '.');
    if (base) {
      type = base + 1;
    }
    if (strcmp(type, "Machine") == 0) {
      return 1;
    }
  }
  return 0;
}

static int compiler_options_use_profile_runtime(const CompilerOptions *options) {
  return options &&
         (options->profile_runtime || options->profile_runtime_ops);
}

static int compiler_options_install_crash_handler(const CompilerOptions *options) {
  if (!options) {
    return 0;
  }
  if (options->generate_stack_trace_support) {
    return 1;
  }
  return options->generate_crash_report && options->building_executable &&
         !options->flat_output && !mtlc_target()->freestanding;
}

typedef struct {
  int enabled;
  double phases_ms[PROFILE_PHASE_COUNT];
} CompilerProfile;

static double compiler_profile_now_ms(void) {
  return mettle_now_ms();
}

static void compiler_profile_init(CompilerProfile *profile, int enabled) {
  if (!profile) {
    return;
  }
  memset(profile, 0, sizeof(*profile));
  profile->enabled = enabled;
}

static double compiler_profile_begin(const CompilerProfile *profile) {
  return (profile && profile->enabled) ? compiler_profile_now_ms() : 0.0;
}

static void compiler_profile_add(CompilerProfile *profile,
                                 MettleCompilerPhase phase,
                                 double started_ms) {
  if (!profile || !profile->enabled || phase < 0 ||
      phase >= PROFILE_PHASE_COUNT) {
    return;
  }
  profile->phases_ms[phase] += compiler_profile_now_ms() - started_ms;
}

static void compiler_profile_print_compile(const CompilerProfile *profile,
                                           const char *input_filename,
                                           int result) {
  double total_ms = 0.0;

  if (!profile || !profile->enabled) {
    return;
  }

  for (int i = 0; i < PROFILE_PHASE_COUNT; i++) {
    total_ms += profile->phases_ms[i];
  }

  fprintf(stderr, "Compilation profile for '%s'%s:\n",
          input_filename ? input_filename : "(unknown)",
          result == 0 ? "" : " (failed)");
  for (int i = 0; i < PROFILE_PHASE_COUNT; i++) {
    double ms = profile->phases_ms[i];
    double percent = total_ms > 0.0 ? (ms * 100.0) / total_ms : 0.0;

    if (ms <= 0.0) {
      continue;
    }
    fprintf(stderr, "  %-20s %9.3f ms  %6.2f%%\n",
            mettle_compiler_phase_name((MettleCompilerPhase)i), ms, percent);
  }
  fprintf(stderr, "  %-20s %9.3f ms  %6.2f%%\n", "total", total_ms, 100.0);
  if (mettle_env_flag("METTLE_ALLOC_REPORT")) {
    mettle_alloc_report();
  }
}

static void compiler_set_phase(MettleCompilerPhase phase) {
  mettle_compiler_ctx_set_phase(phase);
}

static int directory_exists(const char *path) {
  if (!path || path[0] == '\0') {
    return 0;
  }
  return mettle_path_is_directory(path);
}

static char *join_paths(const char *left, const char *right) {
  if (!left || !right) {
    return NULL;
  }

  size_t left_len = strlen(left);
  size_t right_len = strlen(right);
  int has_sep = left_len > 0 &&
                (left[left_len - 1] == '/' || left[left_len - 1] == '\\');
  size_t total = left_len + right_len + (has_sep ? 1 : 2);

  char *joined = malloc(total);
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

static char *directory_from_path(const char *path) {
  if (!path || path[0] == '\0') {
    return NULL;
  }

  const char *last_slash = strrchr(path, '/');
  const char *last_backslash = strrchr(path, '\\');
  const char *last_sep =
      (last_slash > last_backslash) ? last_slash : last_backslash;
  if (!last_sep) {
    return NULL;
  }

  size_t len = (size_t)(last_sep - path);
  char *dir = malloc(len + 1);
  if (!dir) {
    return NULL;
  }

  memcpy(dir, path, len);
  dir[len] = '\0';
  return dir;
}

static int g_compiler_argc = 0;
static char **g_compiler_argv = NULL;

static void compile_mute_output(void) {
#ifdef _WIN32
  FILE *sink = fopen("NUL", "w");
#else
  FILE *sink = fopen("/dev/null", "w");
#endif
  if (sink) {
    fflush(stdout);
    fflush(stderr);
    stdout = sink;
    stderr = sink;
  }
}

static char *get_executable_path(const char *argv0) {
  static char *cached_path = NULL;
  static int cached = 0;
  if (cached) return cached_path ? strdup(cached_path) : NULL;
  cached = 1;

#ifdef _WIN32
  char program_path[4096];
  long long path_length =
      mettle_executable_path(program_path, sizeof(program_path));
  if (path_length > 0 && path_length < (long long)sizeof(program_path)) {
    program_path[path_length] = '\0';
    cached_path = strdup(program_path);
    return cached_path ? strdup(cached_path) : NULL;
  }
  if (argv0 && argv0[0] != '\0') {
    cached_path = strdup(argv0);
    return cached_path ? strdup(cached_path) : NULL;
  }
  return NULL;
#elif defined(__APPLE__)
  uint32_t size = 0;
  if (_NSGetExecutablePath(NULL, &size) != -1 || size == 0) {
    return NULL;
  }
  char *buffer = malloc((size_t)size + 1);
  if (!buffer) {
    return NULL;
  }
  if (_NSGetExecutablePath(buffer, &size) != 0) {
    free(buffer);
    return NULL;
  }
  buffer[size] = '\0';
  cached_path = buffer;
  return strdup(cached_path);
#else
  char buffer[PATH_MAX + 1];
  ssize_t len = (ssize_t)mettle_readlink("/proc/self/exe", buffer, PATH_MAX);
  if (len > 0) {
    buffer[len] = '\0';
    cached_path = strdup(buffer);
    return cached_path ? strdup(cached_path) : NULL;
  }
  if (argv0 && argv0[0] != '\0') {
    cached_path = strdup(argv0);
    return cached_path ? strdup(cached_path) : NULL;
  }
  return NULL;
#endif
}

static char *infer_default_sibling_directory(const char *argv0,
                                             const char *leaf_name,
                                             const char *fallback_path) {
  char *exe_path = get_executable_path(argv0);
  char *exe_dir = directory_from_path(exe_path);

  if (exe_dir) {
    char *parent_dir = join_paths(exe_dir, "..");
    if (parent_dir) {
      char *packaged = join_paths(parent_dir, leaf_name);
      free(parent_dir);
      if (packaged && directory_exists(packaged)) {
        free(exe_path);
        free(exe_dir);
        return packaged;
      }
      free(packaged);
    }

    char *local = join_paths(exe_dir, leaf_name);
    if (local && directory_exists(local)) {
      free(exe_path);
      free(exe_dir);
      return local;
    }
    free(local);
  }

  free(exe_path);
  free(exe_dir);

  if (directory_exists(leaf_name)) {
    return strdup(leaf_name);
  }

  return fallback_path ? strdup(fallback_path) : NULL;
}

static char *infer_default_stdlib_directory(const char *argv0) {
  return infer_default_sibling_directory(argv0, "stdlib", "stdlib");
}

static char *infer_default_runtime_directory(const char *argv0) {
  return infer_default_sibling_directory(argv0, "runtime", NULL);
}

static void ml_opt_set_default_paths(const char *argv0) {
  char *dir = infer_default_sibling_directory(argv0, "mlopt", "tools/mlopt");
  if (!dir) {
    return;
  }
  static const struct {
    const char *env;
    const char *file;
  } resources[] = {
      {"METTLE_ML_MODEL", "gnn_genius.bin"},
      {"METTLE_ML_BWLIB", "bw_lib.txt"},
      {"METTLE_ML_GF2LIB", "gf2_lib1.txt"},
  };
  for (size_t i = 0; i < sizeof(resources) / sizeof(resources[0]); i++) {
    if (getenv(resources[i].env)) {
      continue;
    }
    char *path = join_paths(dir, resources[i].file);
    if (path) {
      char *kv = malloc(strlen(resources[i].env) + strlen(path) + 2);
      if (kv) {
        sprintf(kv, "%s=%s", resources[i].env, path);
        putenv(kv);
      }
      free(path);
    }
  }
  free(dir);
}

static void print_doc_reference(const char *argv0, const char *relative_path) {
  char topic[128];
  size_t n = 0;
  (void)argv0;
  for (; relative_path && relative_path[n] && relative_path[n] != '.' &&
         n + 1 < sizeof(topic);
       n++) {
    char c = relative_path[n];
    topic[n] = (char)(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
  }
  topic[n] = '\0';
  if (mettle_doc_find(topic) >= 0) {
    printf("Doc: mettle docs %s\n", topic);
  }
}

static int print_embedded_doc(const char *topic) {
  int index = mettle_doc_find(topic);
  size_t length = 0;
  const char *text = index >= 0 ? mettle_doc_text((size_t)index, &length) : NULL;
  if (!text) {
    return 0;
  }
  fwrite(text, 1, length, stdout);
  if (length > 0 && text[length - 1] != '\n') {
    fputc('\n', stdout);
  }
  return 1;
}

static void print_doc_title(size_t index) {
  size_t length = 0;
  const char *text = mettle_doc_text(index, &length);
  const char *line = text;
  const char *end = text + length;
  while (line && line < end && *line != '#') {
    const char *next = memchr(line, '\n', (size_t)(end - line));
    line = next ? next + 1 : end;
  }
  while (line && line < end && (*line == '#' || *line == ' ')) {
    line++;
  }
  const char *stop = line;
  while (stop && stop < end && *stop != '\n' && *stop != '\r') {
    stop++;
  }
  printf("  %-24s %.*s\n", mettle_doc_topic(index), (int)(stop - line),
         line ? line : "");
}

static int print_docs_command(const char *program_name, const char *topic) {
  if (topic && print_embedded_doc(topic)) {
    return 0;
  }
  if (topic) {
    fprintf(stderr, "Error: no document named '%s'\n\n", topic);
  }
  FILE *out = topic ? stderr : stdout;
  (void)program_name;
  fprintf(out, "Mettle's documentation is built into the compiler. Print one "
               "with 'mettle docs <topic>':\n\n");
  fflush(out);
  for (size_t i = 0; i < mettle_doc_count(); i++) {
    if (topic) {
      fprintf(stderr, "  %s\n", mettle_doc_topic(i));
    } else {
      print_doc_title(i);
    }
  }
  return topic ? 1 : 0;
}

#define METTLE_HELP_TOPICS                                                     \
  "syntax, build, runtime (alias: heap, gc), interop, stdlib, "                \
  "diagnostics (alias: errors), verify, test (alias: trace), pkg, riscv, "     \
  "bare-metal, uefi"

static int print_help_topic(const char *program_name, const char *argv0,
                            const char *topic) {
  if (!topic || topic[0] == '\0') {
    print_usage(program_name);
    return 0;
  }

  if (strcmp(topic, "all") == 0) {
    static const char *const topics[] = {
        "build",   "runtime", "interop", "stdlib",     "diagnostics",
        "verify",  "test",    "pkg",     "riscv",      "bare-metal",
        "uefi",    "syntax"};
    printf("Mettle help topics\n");
    for (size_t i = 0; i < sizeof(topics) / sizeof(topics[0]); i++) {
      printf("\n");
      print_help_topic(program_name, argv0, topics[i]);
    }
    return 0;
  }

  if (strcmp(topic, "syntax") == 0 || strcmp(topic, "cheatsheet") == 0) {
    print_embedded_doc("syntax");
    return 0;
  }

  if (strcmp(topic, "build") == 0 || strcmp(topic, "compile") == 0) {
#if defined(_WIN32)
    const char *exe = "app.exe";
    const char *format = "a COFF object and links it with Mettle's own PE "
                         "linker, so no other tool is needed";
#elif defined(__APPLE__)
    const char *exe = "app";
    const char *format = "a Mach-O object and links it against libSystem "
                         "with the system cc (METTLE_HOSTED_CC names another)";
#else
    const char *exe = "app";
    const char *format = "an ELF object and links it with Mettle's own ELF "
                         "linker, so no other tool is needed";
#endif
    printf("build: compile and link an executable\n\n");
    printf("  mettle check app.mettle\n"
           "      report errors and warnings and write nothing\n");
    printf("  mettle --build app.mettle -o %s\n"
           "      build an executable\n",
           exe);
    printf("  mettle --build --release app.mettle -o %s\n"
           "      build it optimized and stripped\n",
           exe);
    printf("  mettle run app.mettle [args...]\n"
           "      build in a temporary directory and run\n\n");
    printf("  --build compiles to %s.\n", format);
    printf("  It leaves only the executable; --emit-obj keeps the object "
           "too.\n");
    printf("  --link-arg <arg> passes an extra linker argument (repeatable).\n");
    printf("  --leaks prints every block still allocated at exit with the "
           "line that took it.\n");
    printf("  --error-format=short prints one line per diagnostic and one "
           "for its help.\n");
    print_doc_reference(argv0, "compilation.md");
    return 0;
  }

  if (strcmp(topic, "runtime") == 0 || strcmp(topic, "heap") == 0 ||
      strcmp(topic, "gc") == 0) {
    printf("runtime: Mettle's own freestanding runtime\n\n");
    printf("  There is no GC, C runtime, compiler runtime, async scheduler or "
           "thread pool.\n");
    printf("  Startup, heap, files, text conversion, clocks, threads, sockets "
           "and process calls\n");
    printf("  use Mettle code and direct OS calls.\n\n");
    printf("  Two helper objects are linked only when an object refers to "
           "them:\n");
    printf("    crash_handler.o   symbolized backtraces, for mettle_crash_* "
           "(builds with -d, -s, -g,\n");
    printf("                      or with null and bounds traps on)\n");
    printf("    atomics.o         Win32 and __sync_* wrappers, for "
           "mettle_atomic_* (the interlocked\n");
    printf("                      helpers in std/thread)\n");
    print_doc_reference(argv0, "runtime-model.md");
    return 0;
  }

  if (strcmp(topic, "test") == 0 || strcmp(topic, "tests") == 0 ||
      strcmp(topic, "trace") == 0) {
    printf("test and trace: run code in the compiler, with no machine code "
           "and no link\n\n");
    printf("  mettle test app.mettle [--filter=SUBSTR] [--timeout=SECONDS]\n");
    printf("      Run every @test function in the compiler's interpreter.\n");
    printf("      A failed assert(cond) or assert_eq(left, right) prints as a\n");
    printf("      diagnostic with both values; unfreed allocations and null\n");
    printf("      or out of bounds accesses fail or flag the test. @test\n");
    printf("      functions are type-checked in every build but compiled out\n");
    printf("      of normal binaries.\n\n");
    printf("  mettle trace app.mettle sum_range 0 10\n");
    printf("      Interpret one function on concrete arguments and print its\n");
    printf("      source annotated with the values each line produced.\n");
    print_doc_reference(argv0, "testing.md");
    return 0;
  }

  if (strcmp(topic, "pkg") == 0 || strcmp(topic, "packages") == 0) {
    char *help_argv[] = {(char *)argv0, (char *)"pkg", (char *)"help", NULL};
    mettle_pkg_main(3, help_argv, METTLE_VERSION);
    print_doc_reference(argv0, "packages.md");
    return 0;
  }

  if (strcmp(topic, "verify") == 0 || strcmp(topic, "validation") == 0) {
    printf("verify: check each optimizer pass against its input\n\n");
    printf("  mettle --verify app.mettle\n\n");
    printf("  After every optimization pass, the IR of each changed function runs\n");
    printf("  before and after the pass on generated inputs, and the two runs are\n");
    printf("  compared on return value, buffer bytes, extern call trace and globals.\n");
    printf("  A pass that changes the result is reported with the input that shows\n");
    printf("  it and dropped for that function, and the build goes on from the IR\n");
    printf("  before that pass.\n\n");
    printf("  mettle --verify-stages app.mettle\n\n");
    printf("  Checks each optimizer stage instead of each pass: one SMT query per\n");
    printf("  function and stage, the execution check when the query is out of reach,\n");
    printf("  and the stage rerun pass by pass when either finds a difference. Proofs\n");
    printf("  are kept in proofs.bin in the Mettle cache directory (METTLE_PROOF_CACHE\n");
    printf("  names another file, 0 keeps none), so an unchanged function costs nothing\n");
    printf("  on the next build. Builds run neither check unless asked.\n\n");
    printf("  METTLE_VERIFY_BREAK=pass[:fn]  corrupt one constant after the named\n");
    printf("                                 pass, to test that --verify catches it\n\n");
    printf("  Three modes record a claim without establishing it. Each warns when\n");
    printf("  set, and --verify refuses to run beside one.\n");
    printf("  METTLE_TRUST_REFINEMENTS=1     accept every declared-type conversion\n");
    printf("                                 without running its proof\n");
    printf("  METTLE_TRUST_EFFECTS=1         skip every effect obligation\n");
    printf("  METTLE_TRUST_DEADLINES=1       price an unbounded loop at one turn\n");
    print_doc_reference(argv0, "translation-validation.md");
    return 0;
  }

  if (strcmp(topic, "diagnostics") == 0 || strcmp(topic, "errors") == 0 ||
      strcmp(topic, "warnings") == 0) {
    printf("diagnostics: errors, warnings and the formats they print in\n\n");
    printf("  Every diagnostic carries a stable code (E0001..E0007, "
           "M0101..M0124, R0001..R0005,\n");
    printf("  P0001..P0004, V0001, and more: mettle explain list), a source "
           "snippet\n");
    printf("  with the offending range underlined, and a help suggestion. The "
           "compiler recovers after\n");
    printf("  errors, so one compile reports every problem in the file.\n\n");
    printf("  mettle explain <CODE>       the long text for a code, such as "
           "mettle explain E0004\n");
    printf("  mettle explain list         index of every code\n");
    printf("  mettle explain app.mettle   build it with --release and browse "
           "what the compiler did\n");
    printf("  --error-format=json         one JSON object per diagnostic on "
           "stderr, for editors and CI\n");
    printf("  --error-format=short        one line per diagnostic and one for "
           "its help\n");
    printf("  NO_COLOR                    turn ANSI colors off\n");
    printf("  CLICOLOR_FORCE              turn ANSI colors on\n\n");
    printf("  Warnings cover unused variables (a name that starts with '_' is "
           "exempt), unreachable\n");
    printf("  code, and memory faults the compiler finds, such as use after "
           "free, leaks and double free.\n\n");
    printf("  `explain` also covers the optimizer's decision codes, the ids "
           "--explain prints in\n");
    printf("  brackets after each verdict: mettle explain "
           "dot-shape-address\n");
    print_doc_reference(argv0, "diagnostics.md");
    return 0;
  }

  if (strcmp(topic, "interop") == 0 || strcmp(topic, "c") == 0) {
    printf("interop: calling C and OS APIs\n\n");
    printf("  Declare external C functions with extern fn.\n");
    printf("  Prefer std/win32 for common Windows OS APIs.\n");
    printf("  Use --link-arg for extra linker libraries in --build mode.\n");
    printf("  syscall(number, ...) asks the kernel directly, with no stub to "
           "link.\n");
    printf("  Example:\n");
    printf("    mettle --build --emit-obj --linker internal main.mettle -o "
           "main.exe\n");
    print_doc_reference(argv0, "c-interop.md");
    return 0;
  }

  if (strcmp(topic, "stdlib") == 0) {
    printf("stdlib: where std/ imports come from\n\n");
    printf("  An import of std/... resolves against the standard library that "
           "ships with\n");
    printf("  the compiler. --stdlib <dir> names another root.\n");
    print_doc_reference(argv0, "standard-library.md");
    return 0;
  }

  if (strcmp(topic, "riscv") == 0 || strcmp(topic, "risc-v") == 0) {
    printf("riscv: RISC-V boards and RISC-V Linux\n\n");
    printf("  A board image (riscv64-none, riscv32-none):\n");
    printf("    mettle --release app.mettle --target riscv32-none --board "
           "qemu-virt --emit-flat app.bin\n");
    printf("  A Linux executable (riscv64-linux, riscv32-linux):\n");
    printf("    mettle --build --release app.mettle --target riscv64-linux -o "
           "app\n\n");
    printf("  The boards: qemu-virt, sbi, sifive-e.\n");
    print_doc_reference(argv0, "riscv.md");
    print_doc_reference(argv0, "bare-metal.md");
    return 0;
  }

  if (strcmp(topic, "bare-metal") == 0 || strcmp(topic, "baremetal") == 0) {
    printf("bare-metal: programs with no operating system\n\n");
    printf("  The -none targets (x86_64, aarch64, i386, i8086, riscv64, "
           "riscv32): volatile\n");
    printf("  globals, @naked and @interrupt functions, asm blocks, flat "
           "images (--emit-flat)\n");
    printf("  and, on RISC-V, a board named with --board.\n");
    print_doc_reference(argv0, "bare-metal.md");
    print_doc_reference(argv0, "riscv.md");
    return 0;
  }

  if (strcmp(topic, "uefi") == 0 || strcmp(topic, "efi") == 0) {
    printf("uefi: programs that UEFI firmware starts\n\n");
    printf("  A program with main or efi_main, for x86_64-uefi or "
           "aarch64-uefi:\n");
    printf("    mettle app.mettle --target x86_64-uefi --emit-efi "
           "esp/EFI/BOOT/BOOTX64.EFI\n\n");
    printf("  std/io, std/file, std/fs, std/time, std/random and the heap "
           "work there.\n");
    printf("  std/uefi and the modules under it reach the firmware: files, "
           "the display,\n");
    printf("  ACPI, variables, disks, PCI, processors, and a kernel "
           "handoff.\n");
    print_doc_reference(argv0, "uefi.md");
    print_doc_reference(argv0, "bare-metal.md");
    return 0;
  }

  if (strcmp(topic, "docs") == 0 || strcmp(topic, "topics") == 0) {
    printf("Help topics: " METTLE_HELP_TOPICS "\n");
    printf("Use 'mettle help <topic>' for one, or 'mettle help all' for "
           "everything.\n");
    print_doc_reference(argv0, "LANGUAGE.md");
    return 0;
  }

  fprintf(stderr, "Error: unknown help topic '%s'\n", topic);
  fprintf(stderr, "Available topics: " METTLE_HELP_TOPICS "\n");
  fprintf(stderr, "Try 'mettle help' for general usage.\n");
  return 1;
}

static char *build_sidecar_filename(const char *base_filename,
                                    const char *suffix) {
  if (!base_filename || !suffix) {
    return NULL;
  }

  size_t base_len = strlen(base_filename);
  size_t suffix_len = strlen(suffix);
  char *path = malloc(base_len + suffix_len + 1);
  if (!path) {
    return NULL;
  }

  memcpy(path, base_filename, base_len);
  memcpy(path + base_len, suffix, suffix_len);
  path[base_len + suffix_len] = '\0';
  return path;
}

static char *replace_extension(const char *path, const char *extension) {
  if (!path || !extension) {
    return NULL;
  }

  const char *last_slash = strrchr(path, '/');
  const char *last_backslash = strrchr(path, '\\');
  const char *last_sep =
      (last_slash > last_backslash) ? last_slash : last_backslash;
  const char *last_dot = strrchr(path, '.');
  size_t stem_len =
      (last_dot && (!last_sep || last_dot > last_sep)) ? (size_t)(last_dot - path)
                                                       : strlen(path);
  size_t ext_len = strlen(extension);

  char *result = malloc(stem_len + ext_len + 1);
  if (!result) {
    return NULL;
  }

  memcpy(result, path, stem_len);
  memcpy(result + stem_len, extension, ext_len);
  result[stem_len + ext_len] = '\0';
  return result;
}

int target_argument_is_description(const char *argument);
int load_target_description(CompilerOptions *options);

static int host_target_is_elf(void) {
  BinaryTargetFormat format = mtlc_target()->format;
  return format == BINARY_TARGET_FORMAT_ELF_X64 ||
         format == BINARY_TARGET_FORMAT_ELF_ARM64;
}

static int host_target_is_macho(void) {
  BinaryTargetFormat format = mtlc_target()->format;
  return format == BINARY_TARGET_FORMAT_MACHO_X64 ||
         format == BINARY_TARGET_FORMAT_MACHO_ARM64;
}

static int host_target_is_posix(void) {
  return host_target_is_elf() || host_target_is_macho() ||
         mtlc_target_is_riscv_linux(mtlc_target());
}

static const char *host_arch_name(void) {
  return mtlc_target()->arch == MTLC_TARGET_ARCH_AARCH64 ? "aarch64"
                                                         : "x86_64";
}

static const char *host_target_summary(void) {
  switch (mtlc_target()->format) {
  case BINARY_TARGET_FORMAT_ELF_ARM64:
    return "aarch64-linux (ELF relocatable object)";
  case BINARY_TARGET_FORMAT_MACHO_ARM64:
    return "aarch64-macos (Mach-O)";
  case BINARY_TARGET_FORMAT_MACHO_X64:
    return "x86_64-macos (Mach-O)";
  case BINARY_TARGET_FORMAT_ELF_X64:
    return "x86_64-linux (ELF)";
  case BINARY_TARGET_FORMAT_COFF_WIN64:
  default:
    return "x86_64-windows (COFF)";
  }
}

static char *default_executable_filename(const char *input_filename) {
  if (!input_filename || input_filename[0] == '\0') {
    return NULL;
  }

  if (!host_target_is_posix()) {
    return replace_extension(input_filename, ".exe");
  }

  {
    char *stem = replace_extension(input_filename, "");
    if (stem && strcmp(stem, input_filename) == 0) {
      free(stem);
      return NULL;
    }
    return stem;
  }
}

char *mettle_default_executable_filename(const char *input_filename) {
  return default_executable_filename(input_filename);
}

char *mettle_object_filename_for(const char *executable_filename) {
  return replace_extension(executable_filename,
                           host_target_is_posix() ? ".o" : ".obj");
}

static const char *default_object_output_filename(void) {
  return host_target_is_posix() ? "output.o" : "output.obj";
}

static const char *linker_mode_name(LinkerMode mode) {
  switch (mode) {
  case LINKER_MODE_INTERNAL:
    return "internal";
  case LINKER_MODE_GCC:
    return "gcc";
  case LINKER_MODE_MSVC:
    return "msvc";
  case LINKER_MODE_AUTO:
  default:
    return "auto";
  }
}

static int parse_linker_mode(const char *text, LinkerMode *mode_out) {
  if (!text || !mode_out) {
    return 0;
  }

  if (strcmp(text, "auto") == 0) {
    *mode_out = LINKER_MODE_AUTO;
    return 1;
  }
  if (strcmp(text, "internal") == 0) {
    *mode_out = LINKER_MODE_INTERNAL;
    return 1;
  }
  if (strcmp(text, "gcc") == 0) {
    *mode_out = LINKER_MODE_GCC;
    return 1;
  }
  if (strcmp(text, "msvc") == 0 || strcmp(text, "link") == 0) {
    *mode_out = LINKER_MODE_MSVC;
    return 1;
  }

  return 0;
}

static int object_has_undefined_symbol_prefix(const char *object_path,
                                              const char *prefix) {
  LinkObject *object = NULL;
  char *error_message = NULL;
  size_t i = 0u;
  int found = 0;

  if (!object_path || !prefix) {
    return 0;
  }

  if (!link_object_read(object_path, &object, &error_message)) {
    free(error_message);
    return 1;
  }

  for (i = 0u; i < object->symbol_count; i++) {
    const LinkSymbol *symbol = &object->symbols[i];
    if (symbol->is_auxiliary ||
        symbol->section_index != LINK_SECTION_INDEX_UNDEFINED ||
        !symbol->name) {
      continue;
    }
    if (strncmp(symbol->name, prefix, strlen(prefix)) == 0) {
      found = 1;
      break;
    }
  }

  free(error_message);
  link_object_destroy(object);
  return found;
}

static unsigned short read_u16_le(const unsigned char *p) {
  return (unsigned short)((unsigned)p[0] | ((unsigned)p[1] << 8));
}

static unsigned int read_u32_le(const unsigned char *p) {
  return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
         ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

static unsigned long long read_u64_le(const unsigned char *p) {
  return (unsigned long long)read_u32_le(p) |
         ((unsigned long long)read_u32_le(p + 4) << 32);
}

static int elf_object_has_undefined_symbol_prefix(const char *object_path,
                                                  const char *prefix) {
  static const unsigned char elf_magic[4] = {0x7f, 'E', 'L', 'F'};
  FILE *file = NULL;
  unsigned char *data = NULL;
  long file_size = 0;
  size_t prefix_length = 0u;
  size_t section_count = 0u;
  size_t section_offset = 0u;
  size_t section_header_size = 0u;
  size_t i = 0u;
  int found = 1;

  if (!object_path || !prefix) {
    return 1;
  }

  file = fopen(object_path, "rb");
  if (!file) {
    return 1;
  }
  if (fseek(file, 0, SEEK_END) != 0) {
    fclose(file);
    return 1;
  }
  file_size = ftell(file);
  if (file_size < 64 || fseek(file, 0, SEEK_SET) != 0) {
    fclose(file);
    return 1;
  }
  data = malloc((size_t)file_size);
  if (!data) {
    fclose(file);
    return 1;
  }
  if (fread(data, 1, (size_t)file_size, file) != (size_t)file_size) {
    goto cleanup;
  }

  if (memcmp(data, elf_magic, sizeof(elf_magic)) != 0 || data[4] != 2 ||
      data[5] != 1) {
    goto cleanup;
  }

  section_offset = (size_t)read_u64_le(data + 0x28);
  section_header_size = (size_t)read_u16_le(data + 0x3a);
  section_count = (size_t)read_u16_le(data + 0x3c);
  if (section_header_size < 64u || section_count == 0u ||
      section_offset + section_count * section_header_size >
          (size_t)file_size) {
    goto cleanup;
  }

  prefix_length = strlen(prefix);
  found = 0;

  for (i = 0u; i < section_count; i++) {
    const unsigned char *header = data + section_offset + i * section_header_size;
    size_t symbol_table_offset = 0u;
    size_t symbol_table_size = 0u;
    size_t entry_size = 0u;
    size_t string_index = 0u;
    size_t string_offset = 0u;
    size_t string_size = 0u;
    size_t symbol = 0u;

    if (read_u32_le(header + 4) != 2u) {
      continue;
    }
    symbol_table_offset = (size_t)read_u64_le(header + 0x18);
    symbol_table_size = (size_t)read_u64_le(header + 0x20);
    string_index = (size_t)read_u32_le(header + 0x28);
    entry_size = (size_t)read_u64_le(header + 0x38);
    if (entry_size < 24u || string_index >= section_count ||
        symbol_table_offset + symbol_table_size > (size_t)file_size) {
      found = 1;
      goto cleanup;
    }

    {
      const unsigned char *string_header =
          data + section_offset + string_index * section_header_size;
      string_offset = (size_t)read_u64_le(string_header + 0x18);
      string_size = (size_t)read_u64_le(string_header + 0x20);
      if (string_offset + string_size > (size_t)file_size) {
        found = 1;
        goto cleanup;
      }
    }

    for (symbol = 0u; symbol + entry_size <= symbol_table_size;
         symbol += entry_size) {
      const unsigned char *entry = data + symbol_table_offset + symbol;
      size_t name_offset = (size_t)read_u32_le(entry);
      const char *name = NULL;

      if (read_u16_le(entry + 6) != 0u) {
        continue;
      }
      if (name_offset == 0u || name_offset >= string_size) {
        continue;
      }
      name = (const char *)(data + string_offset + name_offset);
      if (strncmp(name, prefix, prefix_length) == 0) {
        found = 1;
        goto cleanup;
      }
    }
  }

cleanup:
  free(data);
  fclose(file);
  return found;
}

static int macho_object_has_undefined_symbol_prefix(const char *object_path,
                                                    const char *prefix) {
  FILE *file = NULL;
  unsigned char *data = NULL;
  long file_size = 0;
  size_t prefix_length = 0u;
  size_t cursor = 32u;
  size_t commands_end = 0u;
  unsigned int command_count = 0u;
  unsigned int c = 0u;
  int found = 1;

  if (!object_path || !prefix) {
    return 1;
  }
  file = fopen(object_path, "rb");
  if (!file) {
    return 1;
  }
  if (fseek(file, 0, SEEK_END) != 0) {
    fclose(file);
    return 1;
  }
  file_size = ftell(file);
  if (file_size < 32 || fseek(file, 0, SEEK_SET) != 0) {
    fclose(file);
    return 1;
  }
  data = malloc((size_t)file_size);
  if (!data) {
    fclose(file);
    return 1;
  }
  if (fread(data, 1, (size_t)file_size, file) != (size_t)file_size ||
      read_u32_le(data) != 0xfeedfacfu) {
    goto cleanup;
  }
  command_count = read_u32_le(data + 16);
  commands_end = 32u + (size_t)read_u32_le(data + 20);
  if (commands_end > (size_t)file_size) {
    goto cleanup;
  }
  prefix_length = strlen(prefix);
  for (c = 0u; c < command_count && cursor + 8u <= commands_end; c++) {
    const unsigned char *command = data + cursor;
    size_t command_size = (size_t)read_u32_le(command + 4);
    if (command_size < 8u || cursor + command_size > commands_end) {
      goto cleanup;
    }
    if (read_u32_le(command) == 0x2u && command_size >= 24u) {
      size_t symbol_offset = (size_t)read_u32_le(command + 8);
      size_t symbol_count = (size_t)read_u32_le(command + 12);
      size_t string_offset = (size_t)read_u32_le(command + 16);
      size_t string_size = (size_t)read_u32_le(command + 20);
      size_t s = 0u;
      if (symbol_offset + symbol_count * 16u > (size_t)file_size ||
          string_offset + string_size > (size_t)file_size) {
        goto cleanup;
      }
      found = 0;
      for (s = 0u; s < symbol_count; s++) {
        const unsigned char *entry = data + symbol_offset + s * 16u;
        size_t name_offset = (size_t)read_u32_le(entry);
        const char *name = NULL;
        if ((entry[4] & 0x0eu) != 0u || (entry[4] & 0x01u) == 0u ||
            name_offset == 0u || name_offset >= string_size) {
          continue;
        }
        name = (const char *)(data + string_offset + name_offset);
        if (name[0] == '_' && name_offset + 1u + prefix_length <= string_size &&
            strncmp(name + 1, prefix, prefix_length) == 0) {
          found = 1;
          goto cleanup;
        }
      }
      goto cleanup;
    }
    cursor += command_size;
  }

cleanup:
  free(data);
  fclose(file);
  return found;
}

static int object_needs_runtime_object(const char *object_path,
                                       const char *prefix) {
  if (host_target_is_macho()) {
    return macho_object_has_undefined_symbol_prefix(object_path, prefix);
  }
  if (host_target_is_elf()) {
    return elf_object_has_undefined_symbol_prefix(object_path, prefix);
  }
  return object_has_undefined_symbol_prefix(object_path, prefix);
}

static int object_needs_crash_handler(const char *object_path) {
  return object_needs_runtime_object(object_path, "mettle_crash_");
}

static int object_needs_atomics(const char *object_path) {
  return object_needs_runtime_object(object_path, "mettle_atomic_");
}

static int object_needs_parallel_runtime(const char *object_path) {
  return object_needs_runtime_object(object_path, "mettle_parallel_");
}

static int object_needs_profile_runtime(const char *object_path) {
  return object_needs_runtime_object(object_path, "mettle_profile_");
}

static int object_needs_debug_runtime(const char *object_path) {
  return object_needs_runtime_object(object_path, "mettle_dbg_");
}

static int object_needs_safety_runtime(const char *object_path) {
  return object_needs_runtime_object(object_path, "mettle_safety_");
}

static int object_needs_trace_runtime(const char *object_path) {
  return object_needs_runtime_object(object_path, "mettle_trace_");
}

static void live_write_file_list(const char *executable, const char *input) {
  char list_path[4096];
  char full[4096];
  FILE *file;
  if (!executable || !input) {
    return;
  }
  snprintf(list_path, sizeof(list_path), "%s.live.files", executable);
  file = fopen(list_path, "wb");
  if (!file) {
    return;
  }
#ifdef _WIN32
  if (GetFullPathNameA(input, (unsigned long)sizeof(full), full, NULL)) {
    fprintf(file, "%s\n", full);
  }
#else
  if (realpath(input, full)) {
    fprintf(file, "%s\n", full);
  }
#endif
  for (size_t i = 0; i < import_resolver_file_count(); i++) {
    const char *path = import_resolver_file_at(i);
#ifdef _WIN32
    if (path && GetFullPathNameA(path, (unsigned long)sizeof(full), full, NULL)) {
      fprintf(file, "%s\n", full);
    }
#else
    if (path && realpath(path, full)) {
      fprintf(file, "%s\n", full);
    }
#endif
  }
  fclose(file);
}

static int object_needs_live_runtime(const char *object_path) {
  return object_needs_runtime_object(object_path, "mettle_live_");
}

static int object_needs_swap_runtime(const char *object_path) {
  return object_needs_runtime_object(object_path, "mettle_swap_") ||
         object_needs_live_runtime(object_path);
}

static int object_needs_string_runtime(const char *object_path) {
  return object_needs_runtime_object(object_path, "mettle_string_");
}

static int object_needs_tracy_helpers(const char *object_path) {
  return object_needs_runtime_object(object_path, "mettle_tracy_");
}

#define MTLC_ELF_LINK_REPORTED 2

#if defined(__aarch64__)
#define METTLE_DEFAULT_ELF_INTERPRETER "/lib/ld-linux-aarch64.so.1"
#define METTLE_ELF_PAGE_SIZE 0x10000u
#else
#define METTLE_DEFAULT_ELF_INTERPRETER "/lib64/ld-linux-x86-64.so.2"
#define METTLE_ELF_PAGE_SIZE 0x1000u
#endif

static int mettle_elf_dynamic_link_requested(const CompilerOptions *options) {
  return options && (options->shared_library_count > 0u ||
                     options->shared_output || options->export_dynamic);
}

static int mettle_elf_keep_symbols(const CompilerOptions *options) {
  return options &&
         (options->debug_mode || options->generate_debug_symbols ||
          options->generate_line_mapping ||
          options->generate_stack_trace_support || options->tracy ||
          compiler_options_use_profile_runtime(options));
}

#ifndef _WIN32
#define METTLE_ELF_DYNAMIC_LINKER "/lib64/ld-linux-x86-64.so.2"

static char *mettle_gcc_print_file_name(const char *file) {
  char command[256];
  char line[1024];
  FILE *pipe;
  size_t len;

  if (snprintf(command, sizeof(command), "gcc -print-file-name=%s 2>/dev/null",
               file) >= (int)sizeof(command)) {
    return NULL;
  }
  pipe = popen(command, "r");
  if (!pipe) {
    return NULL;
  }
  if (!fgets(line, sizeof(line), pipe)) {
    pclose(pipe);
    return NULL;
  }
  pclose(pipe);
  len = strlen(line);
  while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
    line[--len] = '\0';
  }
  if (!strchr(line, '/')) {
    return NULL;
  }
  return strdup(line);
}

static char *mettle_sibling_path(const char *reference, const char *file) {
  const char *slash = strrchr(reference, '/');
  size_t dir_len;
  char *out;

  if (!slash) {
    return NULL;
  }
  dir_len = (size_t)(slash - reference) + 1u;
  out = malloc(dir_len + strlen(file) + 1u);
  if (!out) {
    return NULL;
  }
  memcpy(out, reference, dir_len);
  strcpy(out + dir_len, file);
  return out;
}

static int mettle_elf_external_linker_requested(const CompilerOptions *options) {
  if (!options) {
    return 0;
  }
  return options->linker_mode == LINKER_MODE_GCC ||
         options->linker_mode == LINKER_MODE_MSVC;
}

static char **mettle_resolve_shared_libraries(const CompilerOptions *options,
                                              size_t *count_out) {
  size_t count = options ? options->shared_library_count : 0u;
  char **paths = NULL;
  size_t i = 0u;

  *count_out = 0u;
  if (count == 0u) {
    return NULL;
  }
  paths = calloc(count, sizeof(char *));
  if (!paths) {
    fprintf(stderr, "Error: Out of memory while resolving libraries\n");
    return NULL;
  }
  for (i = 0u; i < count; i++) {
    const char *name = options->shared_libraries[i];
    char *error_message = NULL;

    if (strchr(name, '/') != NULL) {
      paths[i] = mettle_strdup(name);
    } else {
      paths[i] = elf_shared_library_locate(
          name, options->library_search_paths,
          options->library_search_path_count, &error_message);
    }
    if (!paths[i]) {
      fprintf(stderr, "Error: %s\n",
              error_message ? error_message : "Out of memory");
      free(error_message);
      while (i-- > 0u) {
        free(paths[i]);
      }
      free(paths);
      return NULL;
    }
    free(error_message);
  }
  *count_out = count;
  return paths;
}

static void mettle_free_shared_libraries(char **paths, size_t count) {
  size_t i = 0u;

  for (i = 0u; i < count; i++) {
    free(paths[i]);
  }
  free(paths);
}

static int mettle_link_elf_native(const char *startup_object,
                                  const char *object_filename,
                                  const char *executable_filename,
                                  const char *freestanding_object,
                                  const char *const *extra_objects,
                                  size_t extra_object_count,
                                  int strip_symbols,
                                  const CompilerOptions *options) {
  const char *object_paths[32];
  unsigned char runtime_defaults[32];
  LinkResolutionOptions resolution_options;
  ElfImageOptions emission_options;
  LinkResolution *resolution = NULL;
  char *error_message = NULL;
  char **library_paths = NULL;
  size_t library_count = 0u;
  size_t count = 0u;
  size_t i = 0u;
  int result = 1;

  memset(&resolution_options, 0, sizeof(resolution_options));
  memset(&emission_options, 0, sizeof(emission_options));
  resolution_options.entry_symbol_name = "_start";
  resolution_options.section_alignment = 16u;
  resolution_options.keep_all_sections = options && options->live;
  emission_options.image_base = 0x400000u;
  emission_options.page_size = METTLE_ELF_PAGE_SIZE;
  emission_options.interpreter = METTLE_DEFAULT_ELF_INTERPRETER;

  if (options) {
    if (options->shared_library_count != 0u) {
      library_paths = mettle_resolve_shared_libraries(options, &library_count);
      if (!library_paths) {
        return 1;
      }
    }
    resolution_options.shared_library_paths =
        (const char *const *)library_paths;
    resolution_options.shared_library_path_count = library_count;
    resolution_options.produce_shared_library = options->shared_output;
    if (options->shared_output) {
      resolution_options.entry_symbol_name = NULL;
      emission_options.produce_shared_library = 1;
      emission_options.soname = options->soname;
      emission_options.interpreter = NULL;
      emission_options.image_base = 0u;
    } else if (options->dynamic_linker) {
      emission_options.interpreter = options->dynamic_linker;
    }
    emission_options.export_dynamic = options->export_dynamic;
    emission_options.runpaths = options->runpaths;
    emission_options.runpath_count = options->runpath_count;
  }

  if (mtlc_target()->image_base_set) {
    if (mtlc_target()->image_base % METTLE_ELF_PAGE_SIZE) {
      fprintf(stderr,
              "Error: --image-base 0x%llx is not page-aligned; an ELF image "
              "must load on a 0x%x boundary\n",
              (unsigned long long)mtlc_target()->image_base,
              (unsigned)METTLE_ELF_PAGE_SIZE);
      mettle_free_shared_libraries(library_paths, library_count);
      return 1;
    }
    emission_options.image_base = mtlc_target()->image_base;
  }

  if ((!startup_object && !emission_options.produce_shared_library) ||
      !object_filename || !executable_filename || !freestanding_object ||
      extra_object_count > sizeof(object_paths) / sizeof(object_paths[0]) - 3u) {
    mettle_free_shared_libraries(library_paths, library_count);
    return 1;
  }

  if (startup_object) {
    object_paths[count] = startup_object;
    runtime_defaults[count++] = 1u;
  }
  object_paths[count] = freestanding_object;
  runtime_defaults[count++] = 1u;
  for (i = 0u; i < extra_object_count; i++) {
    if (!extra_objects[i]) {
      continue;
    }
    object_paths[count] = extra_objects[i];
    runtime_defaults[count++] = 1u;
  }
  object_paths[count] = object_filename;
  runtime_defaults[count++] = 0u;

  resolution_options.object_is_runtime_default = runtime_defaults;
  emission_options.strip_symbols = strip_symbols;

  if (!link_resolution_build(object_paths, count, &resolution_options,
                             &resolution, &error_message)) {
    int unresolved = link_error_is_unresolved_report(error_message);
    if (unresolved) {
      fprintf(stderr, "Error: %s\n", error_message);
    } else {
      fprintf(stderr, "Error: Native ELF link failed: %s\n",
              error_message ? error_message : "symbol resolution failed");
    }
    free(error_message);
    mettle_free_shared_libraries(library_paths, library_count);
    return unresolved ? MTLC_ELF_LINK_REPORTED : 1;
  }

  if (!elf_image_emit_executable(resolution, executable_filename,
                                 &emission_options, &error_message)) {
    int unresolved = link_error_is_unresolved_report(error_message);
    if (unresolved) {
      fprintf(stderr, "Error: %s\n", error_message);
    } else {
      fprintf(stderr, "Error: Native ELF link failed: %s\n",
              error_message ? error_message : "image emission failed");
    }
    free(error_message);
    link_resolution_destroy(resolution);
    mettle_free_shared_libraries(library_paths, library_count);
    return unresolved ? MTLC_ELF_LINK_REPORTED : 1;
  }

  if (options && options->live) {
    live_write_file_list(executable_filename, options->input_filename);
    if (!live_write_state(resolution, emission_options.image_base,
                          executable_filename, &error_message)) {
      fprintf(stderr, "Error: %s\n",
              error_message ? error_message : "Failed to write the live state");
      free(error_message);
      remove(executable_filename);
      link_resolution_destroy(resolution);
      mettle_free_shared_libraries(library_paths, library_count);
      return MTLC_ELF_LINK_REPORTED;
    }
  }
  free(error_message);
  link_resolution_destroy(resolution);
  mettle_free_shared_libraries(library_paths, library_count);
  result = 0;
  return result;
}

static int mettle_link_elf_direct(const char *startup_object,
                                  const char *object_filename,
                                  const char *executable_filename,
                                  const char *freestanding_object,
                                  const char *const *extra_objects,
                                  size_t extra_object_count,
                                  int strip_symbols) {
  const char *argv_list[32];
  size_t argc_used = 0u;
  size_t i = 0u;
  int result = 1;

  if (!startup_object || !object_filename || !executable_filename ||
      !freestanding_object ||
      extra_object_count > sizeof(argv_list) / sizeof(argv_list[0]) - 12u) {
    return 1;
  }

  argv_list[argc_used++] = "ld";
  argv_list[argc_used++] = "--gc-sections";
  argv_list[argc_used++] = "-z";
  argv_list[argc_used++] = "noseparate-code";
  argv_list[argc_used++] = "-e";
  argv_list[argc_used++] = "_start";
  if (strip_symbols) {
    argv_list[argc_used++] = "-s";
  }
  argv_list[argc_used++] = "-o";
  argv_list[argc_used++] = executable_filename;
  argv_list[argc_used++] = startup_object;
  argv_list[argc_used++] = freestanding_object;
  argv_list[argc_used++] = object_filename;
  for (i = 0u; i < extra_object_count; i++) {
    if (extra_objects[i]) {
      argv_list[argc_used++] = extra_objects[i];
    }
  }
  argv_list[argc_used] = NULL;

  if (mettle_run_process("ld", argv_list) == 0) {
    result = 0;
  }

  return result;
}

static void elf_select_runtime_helpers(const char *runtime_directory,
                                       const char *object_filename,
                                       int stack_trace, int profile_runtime,
                                       int needs_safety,
                                       char **crash_handler_object,
                                       char **profile_object) {
  if (stack_trace || profile_runtime || needs_safety ||
      object_needs_crash_handler(object_filename)) {
    *crash_handler_object = join_paths(runtime_directory, "crash_handler.o");
  }
  if (profile_runtime) {
    *profile_object = join_paths(runtime_directory, "profile.o");
  }
}

static int object_needs_metal_runtime(const char *object_path) {
  return object_needs_runtime_object(object_path, "mettle_metal_rt_");
}

static int elf_collect_on_demand_objects(const char *runtime_directory,
                                         const char *object_filename,
                                         int live, int shared_output,
                                         char **extra_objects,
                                         size_t *extra_object_count,
                                         size_t *on_demand_object_count) {
  static const struct {
    const char *file;
    const char *shared_file;
    int (*needed)(const char *);
  } on_demand[] = {
      {"string.o", "string.o", object_needs_string_runtime},
      {"swap.o", "swap.o", object_needs_swap_runtime},
      {"safety.o", "safety_shared.o", object_needs_safety_runtime},
      {"trace.o", "trace.o", object_needs_trace_runtime},
      {"debug.o", "debug.o", object_needs_debug_runtime},
      {"atomics.o", "atomics.o", object_needs_atomics},
      {"parallel.o", "parallel.o", object_needs_parallel_runtime},
      {"metal_runtime.o", "metal_runtime.o", object_needs_metal_runtime},
      {"metal_provider.o", "metal_provider.o", object_needs_metal_runtime},
      {"tracy_helpers.o", "tracy_helpers.o", object_needs_tracy_helpers},
      {"live.o", "live.o", object_needs_live_runtime},
  };
  size_t i = 0u;

  for (i = 0u; i < sizeof(on_demand) / sizeof(on_demand[0]); i++) {
    char *candidate = NULL;
    const char *file = shared_output ? on_demand[i].shared_file
                                     : on_demand[i].file;
    int general = on_demand[i].needed == object_needs_string_runtime ||
                  on_demand[i].needed == object_needs_swap_runtime ||
                  on_demand[i].needed == object_needs_safety_runtime ||
                  on_demand[i].needed == object_needs_atomics ||
                  on_demand[i].needed == object_needs_parallel_runtime ||
                  on_demand[i].needed == object_needs_live_runtime;
    if (!(live && general) && !on_demand[i].needed(object_filename)) {
      continue;
    }
    candidate = join_paths(runtime_directory, file);
    if (!candidate) {
      continue;
    }
    if (access(candidate, F_OK) != 0) {
      fprintf(stderr,
              "Error: Program references the %s runtime but '%s' is not in "
              "'%s'\n",
              on_demand[i].file, file, runtime_directory);
      free(candidate);
      return 0;
    }
    extra_objects[(*extra_object_count)++] = candidate;
    *on_demand_object_count = *extra_object_count;
  }
  return 1;
}

static int elf_append_runtime_helpers(int stack_trace, int profile_runtime,
                                      char *crash_handler_object,
                                      char *profile_object,
                                      char **extra_objects,
                                      size_t *extra_object_count) {
  if ((stack_trace || profile_runtime) && !crash_handler_object) {
    fprintf(stderr,
            "Error: Could not locate bundled crash_handler.o for Linux runtime "
            "support\n");
    return 0;
  }
  if (profile_runtime && !profile_object) {
    fprintf(stderr,
            "Error: Could not locate bundled profile.o for Linux runtime "
            "profiling\n");
    return 0;
  }

  if (crash_handler_object) {
    extra_objects[(*extra_object_count)++] = crash_handler_object;
  }
  if (profile_object) {
    extra_objects[(*extra_object_count)++] = profile_object;
  }
  return 1;
}

static char *mettle_link_flag(const char *prefix, const char *value) {
  size_t prefix_length = strlen(prefix);
  size_t value_length = strlen(value);
  char *flag = malloc(prefix_length + value_length + 1u);
  if (flag) {
    memcpy(flag, prefix, prefix_length);
    memcpy(flag + prefix_length, value, value_length + 1u);
  }
  return flag;
}

static char *mettle_write_no_export_map(const char *executable_filename,
                                        const CompilerOptions *options) {
  char *path;
  FILE *file;

  if (options && (options->shared_output || options->export_dynamic)) {
    return NULL;
  }
  path = replace_extension(executable_filename, ".exports.map");
  if (!path) {
    return NULL;
  }
  file = fopen(path, "wb");
  if (!file) {
    free(path);
    return NULL;
  }
  if (fputs("{ local: *; };\n", file) < 0) {
    fclose(file);
    remove(path);
    free(path);
    return NULL;
  }
  fclose(file);
  return path;
}

static size_t elf_cc_fixed_flags(char **argv_list, size_t used,
                                 const CompilerOptions *options,
                                 const char *cc) {
  argv_list[used++] = (char *)cc;
  argv_list[used++] = (char *)"-nostdlib";
  argv_list[used++] = (char *)"-nostartfiles";
  argv_list[used++] = (char *)"-nodefaultlibs";
  argv_list[used++] = (char *)"-no-pie";
  argv_list[used++] = (char *)"-Wl,--gc-sections";
  argv_list[used++] = (char *)"-Wl,-e,_start";
  if (!mettle_elf_keep_symbols(options)) {
    argv_list[used++] = (char *)"-s";
  }
  if (options && options->static_link) {
    argv_list[used++] = (char *)"-static";
  }
  return used;
}

static int elf_link_with_cc(const CompilerOptions *options, const char *cc,
                            const char *startup_object,
                            const char *freestanding_object,
                            const char *object_filename,
                            const char *executable_filename,
                            char **extra_objects, size_t extra_object_count) {
  size_t max_args =
      20u + 8u + 6u + 2u + (options ? options->link_argument_count : 0u);
  char **argv_list = malloc(sizeof(*argv_list) * max_args);
  char *no_export_map = NULL;
  char *no_export_flag = NULL;
  size_t used = 0u;
  int linked;

  if (!argv_list) {
    fprintf(stderr, "Error: Failed to allocate ELF link argv\n");
    return 1;
  }
  used = elf_cc_fixed_flags(argv_list, used, options, cc);
  argv_list[used++] = (char *)startup_object;
  argv_list[used++] = (char *)freestanding_object;
  argv_list[used++] = (char *)object_filename;
  for (size_t i = 0u; i < extra_object_count; i++) {
    if (extra_objects[i]) {
      argv_list[used++] = extra_objects[i];
    }
  }
  argv_list[used++] = (char *)"-o";
  argv_list[used++] = (char *)executable_filename;
  if (options) {
    for (size_t i = 0; i < options->link_argument_count; i++) {
      const char *arg = options->link_arguments[i];
      if (!arg || arg[0] == '\0') {
        continue;
      }
      argv_list[used++] = (char *)arg;
    }
  }
  no_export_map = mettle_write_no_export_map(executable_filename, options);
  if (no_export_map) {
    no_export_flag = mettle_link_flag("-Wl,--version-script=", no_export_map);
    if (no_export_flag) {
      argv_list[used++] = no_export_flag;
    }
  }
  argv_list[used] = NULL;
  linked = mettle_run_process(cc, (const char *const *)argv_list) == 0;
  if (!linked) {
    fprintf(stderr, "Error: %s failed to produce an ELF executable\n", cc);
  }
  if (no_export_map) {
    remove(no_export_map);
    free(no_export_map);
  }
  free(no_export_flag);
  free(argv_list);
  return linked ? 0 : 1;
}

static int elf_prepare_runtime_objects(const CompilerOptions *options,
                                       const char *object_filename,
                                       const char *runtime_directory,
                                       int stack_trace, int profile_runtime,
                                       char **freestanding_object,
                                       char **crash_handler_object,
                                       char **profile_object,
                                       char **extra_objects,
                                       size_t *extra_object_count,
                                       size_t *on_demand_object_count) {
  int needs_safety;

  if (!runtime_directory) {
    return 1;
  }
  *freestanding_object = join_paths(runtime_directory,
                                    options && options->shared_output
                                        ? "freestanding_shared.o"
                                        : "freestanding.o");
  needs_safety = object_needs_safety_runtime(object_filename);
  elf_select_runtime_helpers(runtime_directory, object_filename,
                             stack_trace || (options && options->live),
                             profile_runtime, needs_safety,
                             crash_handler_object, profile_object);
  return elf_collect_on_demand_objects(
      runtime_directory, object_filename, options && options->live,
      options && options->shared_output,
      extra_objects, extra_object_count, on_demand_object_count);
}

static int g_link_output_ownership_verified;

static int mettle_hosted_runtime_requested(void) {
  const char *setting = getenv("METTLE_HOSTED_RUNTIME");
  if (setting && setting[0]) {
    return setting[0] != '0';
  }
#if defined(MT_HOSTED)
  return 1;
#else
  return 0;
#endif
}

static int mettle_hosted_add_flag(const char **argv_list, size_t *used,
                                  char **owned, size_t *owned_count,
                                  const char *prefix, const char *value) {
  char *flag = mettle_link_flag(prefix, value);
  if (!flag) {
    return 0;
  }
  owned[(*owned_count)++] = flag;
  argv_list[(*used)++] = flag;
  return 1;
}

static int mettle_hosted_add_mode_flags(const char **argv_list, size_t *used,
                                        char **owned, size_t *owned_count,
                                        const CompilerOptions *options) {
  int shared_output = options && options->shared_output;

  argv_list[(*used)++] = shared_output ? "-shared" : "-no-pie";
  argv_list[(*used)++] = "-Wl,--gc-sections";
  argv_list[(*used)++] = "-Wl,-z,noexecstack";
  if (shared_output) {
    argv_list[(*used)++] = "-Wl,-Bsymbolic";
    argv_list[(*used)++] = "-Wl,-z,notext";
  }
  if (!mettle_elf_keep_symbols(options)) {
    argv_list[(*used)++] = "-s";
  }
  if (!options) {
    return 1;
  }
  if (options->static_link) {
    argv_list[(*used)++] = "-static";
  }
  if (options->export_dynamic) {
    argv_list[(*used)++] = "-rdynamic";
  }
  if (shared_output && options->soname) {
    return mettle_hosted_add_flag(argv_list, used, owned, owned_count,
                                  "-Wl,-soname,", options->soname);
  }
  if (!shared_output && options->dynamic_linker) {
    return mettle_hosted_add_flag(argv_list, used, owned, owned_count,
                                  "-Wl,--dynamic-linker=",
                                  options->dynamic_linker);
  }
  return 1;
}

static int mettle_hosted_add_library_flags(const char **argv_list,
                                           size_t *used, char **owned,
                                           size_t *owned_count,
                                           const CompilerOptions *options) {
  size_t i;

  if (!options) {
    return 1;
  }
  for (i = 0u; i < options->library_search_path_count; i++) {
    if (!mettle_hosted_add_flag(argv_list, used, owned, owned_count, "-L",
                                options->library_search_paths[i])) {
      return 0;
    }
  }
  for (i = 0u; i < options->runpath_count; i++) {
    if (!mettle_hosted_add_flag(argv_list, used, owned, owned_count,
                                "-Wl,-rpath,", options->runpaths[i])) {
      return 0;
    }
  }
  for (i = 0u; i < options->shared_library_count; i++) {
    const char *name = options->shared_libraries[i];
    if (strchr(name, '/')) {
      argv_list[(*used)++] = name;
    } else if (!mettle_hosted_add_flag(argv_list, used, owned, owned_count,
                                       "-l", name)) {
      return 0;
    }
  }
  for (i = 0u; i < options->link_argument_count; i++) {
    const char *argument = options->link_arguments[i];
    if (argument && argument[0]) {
      argv_list[(*used)++] = argument;
    }
  }
  return 1;
}

static int mettle_link_elf_hosted(const char *object_filename,
                                  const char *executable_filename,
                                  const CompilerOptions *options,
                                  const char *runtime_directory) {
  char *crash_handler_object = NULL;
  char *profile_object = NULL;
  char *freestanding_object = NULL;
  char *extra_objects[16];
  size_t extra_object_count = 0u;
  size_t on_demand_object_count = 0u;
  const char *cc = getenv("METTLE_HOSTED_CC");
  const char **argv_list = NULL;
  char **owned = NULL;
  char *no_export_map = NULL;
  size_t owned_count = 0u;
  size_t used = 0u;
  size_t capacity;
  size_t i;
  int profile_runtime =
      options && (compiler_options_use_profile_runtime(options) ||
                  options->pgo_gen)
          ? 1
          : 0;
  int stack_trace = compiler_options_install_crash_handler(options);
  int result = 1;
  char reason[256];

  memset(extra_objects, 0, sizeof(extra_objects));
  if (!cc || !cc[0]) {
    cc = "cc";
  }
  if (!elf_prepare_runtime_objects(options, object_filename, runtime_directory,
                                   stack_trace, profile_runtime,
                                   &freestanding_object, &crash_handler_object,
                                   &profile_object, extra_objects,
                                   &extra_object_count,
                                   &on_demand_object_count)) {
    goto cleanup;
  }
  if (!freestanding_object || access(freestanding_object, F_OK) != 0) {
    fprintf(stderr,
            "Error: Required hosted runtime object not found in '%s'\n",
            runtime_directory ? runtime_directory : "");
    goto cleanup;
  }
  if (!elf_append_runtime_helpers(stack_trace, profile_runtime,
                                  crash_handler_object, profile_object,
                                  extra_objects, &extra_object_count)) {
    goto cleanup;
  }

  capacity = 25u + extra_object_count +
             (options ? options->link_argument_count +
                            options->shared_library_count +
                            options->library_search_path_count +
                            options->runpath_count
                      : 0u);
  argv_list = calloc(capacity, sizeof(*argv_list));
  owned = calloc(capacity, sizeof(*owned));
  if (!argv_list || !owned) {
    fprintf(stderr, "Error: Failed to allocate the hosted link command\n");
    goto cleanup;
  }

  argv_list[used++] = cc;
  if (!mettle_hosted_add_mode_flags(argv_list, &used, owned, &owned_count,
                                    options)) {
    goto cleanup;
  }
  argv_list[used++] = freestanding_object;
  argv_list[used++] = object_filename;
  for (i = 0u; i < extra_object_count; i++) {
    if (extra_objects[i]) {
      argv_list[used++] = extra_objects[i];
    }
  }
  argv_list[used++] = "-o";
  argv_list[used++] = executable_filename;
  if (!mettle_hosted_add_library_flags(argv_list, &used, owned, &owned_count,
                                       options)) {
    goto cleanup;
  }
  argv_list[used++] = "-pthread";
  argv_list[used++] = "-ldl";
  no_export_map =
      mettle_write_no_export_map(executable_filename, options);
  if (no_export_map &&
      !mettle_hosted_add_flag(argv_list, &used, owned, &owned_count,
                              "-Wl,--version-script=", no_export_map)) {
    goto cleanup;
  }
  argv_list[used] = NULL;

  if (mettle_run_process(cc, argv_list) != 0) {
    fprintf(stderr, "Error: %s failed to link the hosted executable '%s'\n",
            cc, executable_filename);
    goto cleanup;
  }
  if (!mettle_verify_owned_dynamic_executable(executable_filename, reason,
                                              sizeof(reason))) {
    fprintf(stderr, "Error: Refusing linked output '%s': %s\n",
            executable_filename, reason);
    remove(executable_filename);
    goto cleanup;
  }
  g_link_output_ownership_verified = 1;
  result = 0;

cleanup:
  if (no_export_map) {
    remove(no_export_map);
    free(no_export_map);
  }
  for (i = 0u; i < owned_count; i++) {
    free(owned[i]);
  }
  free(owned);
  free(argv_list);
  for (i = 0u; i < on_demand_object_count; i++) {
    free(extra_objects[i]);
  }
  free(crash_handler_object);
  free(profile_object);
  free(freestanding_object);
  return result;
}

static int macho_file_is_executable_image(const char *path, char *reason,
                                          size_t reason_size) {
  unsigned char header[16];
  FILE *file = fopen(path, "rb");
  size_t got;
  unsigned int filetype;
  if (!file) {
    snprintf(reason, reason_size, "cannot open the linked output");
    return 0;
  }
  got = fread(header, 1, sizeof(header), file);
  fclose(file);
  if (got != sizeof(header) || read_u32_le(header) != 0xfeedfacfu) {
    snprintf(reason, reason_size, "the linked output is not a 64-bit Mach-O");
    return 0;
  }
  filetype = read_u32_le(header + 12);
  if (filetype != 2u && filetype != 6u) {
    snprintf(reason, reason_size,
             "the linked output is Mach-O file type %u, not an executable or "
             "a dynamic library",
             filetype);
    return 0;
  }
  return 1;
}

static int mettle_link_macho_hosted(const char *object_filename,
                                    const char *executable_filename,
                                    const CompilerOptions *options,
                                    const char *runtime_directory) {
  char *crash_handler_object = NULL;
  char *profile_object = NULL;
  char *freestanding_object = NULL;
  char *extra_objects[16];
  size_t extra_object_count = 0u;
  size_t on_demand_object_count = 0u;
  const char *cc = getenv("METTLE_HOSTED_CC");
  const char **argv_list = NULL;
  char **owned = NULL;
  size_t owned_count = 0u;
  size_t used = 0u;
  size_t capacity;
  size_t i;
  int shared_output = options && options->shared_output;
  int metal = object_needs_metal_runtime(object_filename);
  int profile_runtime =
      options && (compiler_options_use_profile_runtime(options) ||
                  options->pgo_gen)
          ? 1
          : 0;
  int stack_trace = compiler_options_install_crash_handler(options);
  int result = 1;
  char reason[256];

  memset(extra_objects, 0, sizeof(extra_objects));
  if (!cc || !cc[0]) {
    cc = "cc";
  }
  if (options && options->static_link) {
    fprintf(stderr,
            "Error: macOS has no static executables; libSystem is always "
            "linked dynamically, so drop --static\n");
    return 1;
  }
  if (options && options->dynamic_linker) {
    fprintf(stderr,
            "Error: --dynamic-linker names an ELF interpreter; macOS "
            "executables always load through dyld\n");
    return 1;
  }
  if (!elf_prepare_runtime_objects(options, object_filename, runtime_directory,
                                   stack_trace, profile_runtime,
                                   &freestanding_object, &crash_handler_object,
                                   &profile_object, extra_objects,
                                   &extra_object_count,
                                   &on_demand_object_count)) {
    goto cleanup;
  }
  if (!freestanding_object || access(freestanding_object, F_OK) != 0) {
    fprintf(stderr,
            "Error: Required hosted runtime object not found in '%s'\n",
            runtime_directory ? runtime_directory : "");
    goto cleanup;
  }
  if (!elf_append_runtime_helpers(stack_trace, profile_runtime,
                                  crash_handler_object, profile_object,
                                  extra_objects, &extra_object_count)) {
    goto cleanup;
  }

  capacity = 32u + extra_object_count +
             (options ? options->link_argument_count +
                            options->shared_library_count +
                            options->library_search_path_count +
                            options->runpath_count
                      : 0u);
  argv_list = calloc(capacity, sizeof(*argv_list));
  owned = calloc(capacity, sizeof(*owned));
  if (!argv_list || !owned) {
    fprintf(stderr, "Error: Failed to allocate the macOS link command\n");
    goto cleanup;
  }

  argv_list[used++] = cc;
  argv_list[used++] = "-Wl,-dead_strip";
  if (shared_output) {
    argv_list[used++] = "-dynamiclib";
    if (options->soname &&
        !mettle_hosted_add_flag(argv_list, &used, owned, &owned_count,
                                "-Wl,-install_name,", options->soname)) {
      goto cleanup;
    }
  }
  if (!mettle_elf_keep_symbols(options)) {
    argv_list[used++] = "-Wl,-S";
  }
  if (options && options->export_dynamic) {
    argv_list[used++] = "-Wl,-export_dynamic";
  }
  argv_list[used++] = freestanding_object;
  argv_list[used++] = object_filename;
  for (i = 0u; i < extra_object_count; i++) {
    if (extra_objects[i]) {
      argv_list[used++] = extra_objects[i];
    }
  }
  argv_list[used++] = "-o";
  argv_list[used++] = executable_filename;
  if (!mettle_hosted_add_library_flags(argv_list, &used, owned, &owned_count,
                                       options)) {
    goto cleanup;
  }
  if (metal) {
    argv_list[used++] = "-framework";
    argv_list[used++] = "Metal";
    argv_list[used++] = "-framework";
    argv_list[used++] = "Foundation";
    argv_list[used++] = "-lobjc";
  }
  argv_list[used++] = "-pthread";
  argv_list[used] = NULL;

  if (mettle_run_process(cc, argv_list) != 0) {
    fprintf(stderr, "Error: %s failed to link the macOS executable '%s'\n",
            cc, executable_filename);
    goto cleanup;
  }
  if (!macho_file_is_executable_image(executable_filename, reason,
                                      sizeof(reason))) {
    fprintf(stderr, "Error: Refusing linked output '%s': %s\n",
            executable_filename, reason);
    remove(executable_filename);
    goto cleanup;
  }
  g_link_output_ownership_verified = 1;
  result = 0;

cleanup:
  for (i = 0u; i < owned_count; i++) {
    free(owned[i]);
  }
  free(owned);
  free(argv_list);
  for (i = 0u; i < on_demand_object_count; i++) {
    free(extra_objects[i]);
  }
  free(crash_handler_object);
  free(profile_object);
  free(freestanding_object);
  return result;
}

static int mettle_link_elf_executable(const char *object_filename,
                                      const char *executable_filename,
                                      const CompilerOptions *options,
                                      const char *runtime_directory) {
  char *crash_handler_object = NULL;
  char *profile_object = NULL;
  char *freestanding_object = NULL;
  char *startup_object = NULL;
  char *extra_objects[16];
  size_t extra_object_count = 0u;
  size_t on_demand_object_count = 0u;
  size_t extra_index = 0u;
  const char *cc = "gcc";
  int result = 1;
  int profile_runtime =
      options && (compiler_options_use_profile_runtime(options) ||
                  options->pgo_gen)
          ? 1
          : 0;
  int stack_trace = compiler_options_install_crash_handler(options);

  if (host_target_is_macho()) {
    return mettle_link_macho_hosted(object_filename, executable_filename,
                                    options, runtime_directory);
  }
  if (mettle_hosted_runtime_requested()) {
    return mettle_link_elf_hosted(object_filename, executable_filename,
                                  options, runtime_directory);
  }

  memset(extra_objects, 0, sizeof(extra_objects));

  if (!elf_prepare_runtime_objects(options, object_filename, runtime_directory,
                                   stack_trace, profile_runtime,
                                   &freestanding_object, &crash_handler_object,
                                   &profile_object, extra_objects,
                                   &extra_object_count,
                                   &on_demand_object_count)) {
    goto cleanup;
  }

  if (!freestanding_object || access(freestanding_object, F_OK) != 0) {
    fprintf(stderr,
            "Error: Required freestanding runtime object not found in '%s'\n",
            runtime_directory ? runtime_directory : "");
    goto cleanup;
  }
  if (!(options && options->shared_output)) {
    startup_object = replace_extension(executable_filename, ".startup.o");
    if (!startup_object ||
        binary_write_program_startup_object(
            startup_object, profile_runtime, stack_trace,
            options && options->main_wants_argc_argv ? 1 : 0) != 0) {
      fprintf(stderr, "Error: Could not generate freestanding ELF startup\n");
      goto cleanup;
    }
  }

  if (!elf_append_runtime_helpers(stack_trace, profile_runtime,
                                 crash_handler_object, profile_object,
                                 extra_objects, &extra_object_count)) {
    goto cleanup;
  }

  int native_status = 1;
  if (!(options && options->link_argument_count > 0) &&
      !mettle_elf_external_linker_requested(options)) {
    native_status = mettle_link_elf_native(
        startup_object, object_filename, executable_filename,
        freestanding_object, (const char *const *)extra_objects,
        extra_object_count, !mettle_elf_keep_symbols(options), options);
    if (native_status == 0) {
      result = 0;
    }
  }

  if (native_status == MTLC_ELF_LINK_REPORTED) {
    goto cleanup;
  }

  if (mettle_elf_dynamic_link_requested(options)) {
    if (result != 0) {
      fprintf(stderr,
              "Error: The internal ELF linker could not produce '%s'\n",
              executable_filename);
    }
    goto cleanup;
  }

  if (result != 0 && !(options && options->link_argument_count > 0) &&
      mettle_link_elf_direct(startup_object, object_filename,
                             executable_filename, freestanding_object,
                             (const char *const *)extra_objects,
                             extra_object_count,
                             !mettle_elf_keep_symbols(options)) == 0) {
    result = 0;
  }

  if (result != 0 &&
      elf_link_with_cc(options, cc, startup_object, freestanding_object,
                       object_filename, executable_filename, extra_objects,
                       extra_object_count) == 0) {
    result = 0;
  }

cleanup:
  if (startup_object) {
    unlink(startup_object);
  }
  for (extra_index = 0u; extra_index < on_demand_object_count; extra_index++) {
    free(extra_objects[extra_index]);
  }
  free(crash_handler_object);
  free(profile_object);
  free(freestanding_object);
  free(startup_object);
  return result;
}
#endif

static int g_link_output_ownership_verified;

#ifdef _WIN32
typedef struct {
  char **items;
  size_t count;
  size_t capacity;
} StringList;

static void string_list_destroy(StringList *list) {
  size_t i = 0u;

  if (!list) {
    return;
  }

  for (i = 0u; i < list->count; i++) {
    free(list->items[i]);
  }

  free(list->items);
  memset(list, 0, sizeof(*list));
}

static int string_list_contains(const StringList *list, const char *value) {
  size_t i = 0u;

  if (!list || !value) {
    return 0;
  }

  for (i = 0u; i < list->count; i++) {
    if (list->items[i] && strcmp(list->items[i], value) == 0) {
      return 1;
    }
  }

  return 0;
}

static int string_list_append_owned(StringList *list, char *value) {
  char **grown = NULL;
  size_t new_capacity = 0u;

  if (!list || !value) {
    free(value);
    return 0;
  }
  if (string_list_contains(list, value)) {
    free(value);
    return 1;
  }

  if (list->count == list->capacity) {
    new_capacity = list->capacity ? list->capacity * 2u : 4u;
    grown = realloc(list->items, new_capacity * sizeof(char *));
    if (!grown) {
      free(value);
      return 0;
    }
    list->items = grown;
    list->capacity = new_capacity;
  }

  list->items[list->count++] = value;
  return 1;
}

static int string_list_append_copy(StringList *list, const char *value) {
  char *copy = NULL;

  if (!value) {
    return 0;
  }

  copy = strdup(value);
  if (!copy) {
    return 0;
  }

  return string_list_append_owned(list, copy);
}

static int path_exists_windows(const char *path) {
  return path && path[0] != '\0' && _access(path, 0) == 0;
}

static int text_ends_with_ignore_case(const char *text, const char *suffix) {
  size_t text_length = 0u;
  size_t suffix_length = 0u;
  size_t i = 0u;

  if (!text || !suffix) {
    return 0;
  }

  text_length = strlen(text);
  suffix_length = strlen(suffix);
  if (suffix_length > text_length) {
    return 0;
  }

  for (i = 0u; i < suffix_length; i++) {
    unsigned char left =
        (unsigned char)text[text_length - suffix_length + i];
    unsigned char right = (unsigned char)suffix[i];
    if (tolower(left) != tolower(right)) {
      return 0;
    }
  }

  return 1;
}

static char *normalize_link_library_name(const char *argument,
                                         const char *extension) {
  size_t length = 0u;
  size_t extension_length = 0u;
  char *normalized = NULL;

  if (!argument || !extension) {
    return NULL;
  }

  length = strlen(argument);
  extension_length = strlen(extension);
  if (text_ends_with_ignore_case(argument, extension)) {
    return strdup(argument);
  }

  normalized = malloc(length + extension_length + 1u);
  if (!normalized) {
    return NULL;
  }

  memcpy(normalized, argument, length);
  memcpy(normalized + length, extension, extension_length + 1u);
  return normalized;
}

static int resolve_import_library_path(const char *library_name,
                                       const StringList *search_directories,
                                       StringList *resolved_paths) {
  char *candidate = NULL;
  char *env_copy = NULL;
  char *token = NULL;

  if (!library_name || !resolved_paths) {
    return 0;
  }

  if (strchr(library_name, '\\') || strchr(library_name, '/') ||
      strchr(library_name, ':') || path_exists_windows(library_name)) {
    return string_list_append_copy(resolved_paths, library_name);
  }

  if (search_directories) {
    size_t i = 0u;
    for (i = 0u; i < search_directories->count; i++) {
      candidate = join_paths(search_directories->items[i], library_name);
      if (!candidate) {
        return 0;
      }
      if (path_exists_windows(candidate)) {
        return string_list_append_owned(resolved_paths, candidate);
      }
      free(candidate);
      candidate = NULL;
    }
  }

  const char *lib_env = getenv("LIB");
  env_copy = lib_env ? strdup(lib_env) : NULL;
  token = env_copy ? strtok(env_copy, ";") : NULL;
  while (token) {
    candidate = join_paths(token, library_name);
    if (!candidate) {
      free(env_copy);
      return 0;
    }
    if (path_exists_windows(candidate)) {
      free(env_copy);
      return string_list_append_owned(resolved_paths, candidate);
    }
    free(candidate);
    candidate = NULL;
    token = strtok(NULL, ";");
  }
  free(env_copy);

  return string_list_append_copy(resolved_paths, library_name);
}

static int collect_internal_link_imports(const CompilerOptions *options,
                                          int include_shell32,
                                          StringList *import_library_paths,
                                          StringList *import_dll_names,
                                          char **error_message_out) {
  static const char *default_import_dlls[] = {
      "kernel32.dll", "ws2_32.dll", "user32.dll",
      "gdi32.dll",    "advapi32.dll", "winmm.dll"};
  size_t i = 0u;
  StringList search_directories = {0};

  if (error_message_out) {
    *error_message_out = NULL;
  }
  if (!import_library_paths || !import_dll_names) {
    return 0;
  }

  for (i = 0u; i < sizeof(default_import_dlls) / sizeof(default_import_dlls[0]);
       i++) {
    if (!string_list_append_copy(import_dll_names, default_import_dlls[i])) {
      if (error_message_out) {
        *error_message_out =
            strdup("Out of memory while preparing internal linker defaults");
      }
      string_list_destroy(&search_directories);
      return 0;
    }
  }

  if (include_shell32) {
    if (!string_list_append_copy(import_dll_names, "shell32.dll")) {
      if (error_message_out) {
        *error_message_out =
            strdup("Out of memory while preparing internal linker defaults");
      }
      string_list_destroy(&search_directories);
      return 0;
    }
  }

  if (options && options->tracy) {
    static const char *tracy_import_dlls[] = {"secur32.dll", "dbghelp.dll"};
    for (i = 0u; i < sizeof(tracy_import_dlls) / sizeof(tracy_import_dlls[0]); i++) {
      if (!string_list_append_copy(import_dll_names, tracy_import_dlls[i])) {
        if (error_message_out) {
          *error_message_out =
              strdup("Out of memory while preparing Tracy linker imports");
        }
        string_list_destroy(&search_directories);
        return 0;
      }
    }
  }

  if (!options) {
    string_list_destroy(&search_directories);
    return 1;
  }

  for (i = 0u; i < options->link_argument_count; i++) {
    const char *argument = options->link_arguments[i];

    if (!argument || argument[0] == '\0') {
      continue;
    }
    if (strncmp(argument, "-L", 2) == 0 && argument[2] != '\0') {
      if (!string_list_append_copy(&search_directories, argument + 2)) {
        if (error_message_out) {
          *error_message_out = strdup("Out of memory while storing internal linker search directories");
        }
        string_list_destroy(&search_directories);
        return 0;
      }
      continue;
    }
  }

  for (i = 0u; i < options->link_argument_count; i++) {
    const char *argument = options->link_arguments[i];
    char *normalized = NULL;

    if (!argument || argument[0] == '\0') {
      continue;
    }
    if (strncmp(argument, "-L", 2) == 0 && argument[2] != '\0') {
      continue;
    }
    if (strncmp(argument, "-l", 2) == 0 && argument[2] != '\0') {
      normalized = normalize_link_library_name(argument + 2u, ".dll");
      if (!normalized) {
        if (error_message_out) {
          *error_message_out = strdup("Out of memory while preparing internal linker DLL imports");
        }
        string_list_destroy(&search_directories);
        return 0;
      }
      if (!string_list_append_owned(import_dll_names, normalized)) {
        if (error_message_out) {
          *error_message_out = strdup("Out of memory while preparing internal linker DLL imports");
        }
        string_list_destroy(&search_directories);
        return 0;
      }
      continue;
    }
    if (text_ends_with_ignore_case(argument, ".lib")) {
      if (!resolve_import_library_path(argument, &search_directories,
                                       import_library_paths)) {
        if (error_message_out) {
          *error_message_out = strdup("Out of memory while preparing internal linker import libraries");
        }
        string_list_destroy(&search_directories);
        return 0;
      }
    }
  }

  string_list_destroy(&search_directories);
  return 1;
}

static int append_internal_link_object_args(const CompilerOptions *options,
                                            const char **object_paths,
                                            size_t object_capacity,
                                            size_t *object_count) {
  size_t i = 0u;
  if (!options || !object_paths || !object_count) {
    return 1;
  }

  for (i = 0u; i < options->link_argument_count; i++) {
    const char *argument = options->link_arguments[i];
    if (!argument || argument[0] == '\0') {
      continue;
    }
    if (!text_ends_with_ignore_case(argument, ".o") &&
        !text_ends_with_ignore_case(argument, ".obj")) {
      continue;
    }
    if (*object_count >= object_capacity) {
      return 0;
    }
    object_paths[(*object_count)++] = argument;
  }

  return 1;
}

static int compiler_options_use_tracy(const CompilerOptions *options) {
  return options && options->tracy;
}

static int append_argument_text(char *buffer, size_t buffer_size, size_t *offset,
                                const char *text) {
  if (!buffer || !offset || !text) {
    return 0;
  }

  size_t text_len = strlen(text);
  if (*offset + text_len >= buffer_size) {
    return 0;
  }

  memcpy(buffer + *offset, text, text_len);
  *offset += text_len;
  buffer[*offset] = '\0';
  return 1;
}

static int append_quoted_argument(char *buffer, size_t buffer_size,
                                  size_t *offset, const char *argument) {
  if (!append_argument_text(buffer, buffer_size, offset, "\"")) {
    return 0;
  }
  if (!append_argument_text(buffer, buffer_size, offset, argument)) {
    return 0;
  }
  return append_argument_text(buffer, buffer_size, offset, "\"");
}

static int append_msvc_link_argument(char *buffer, size_t buffer_size,
                                     size_t *offset, const char *argument) {
  if (!argument || argument[0] == '\0') {
    return 1;
  }

  if (strncmp(argument, "-l", 2) == 0 && argument[2] != '\0') {
    if (!append_argument_text(buffer, buffer_size, offset, " ")) {
      return 0;
    }
    if (!append_argument_text(buffer, buffer_size, offset, argument + 2)) {
      return 0;
    }
    return append_argument_text(buffer, buffer_size, offset, ".lib");
  }

  if (strncmp(argument, "-L", 2) == 0 && argument[2] != '\0') {
    if (!append_argument_text(buffer, buffer_size, offset, " /LIBPATH:\"")) {
      return 0;
    }
    if (!append_argument_text(buffer, buffer_size, offset, argument + 2)) {
      return 0;
    }
    return append_argument_text(buffer, buffer_size, offset, "\"");
  }

  if (!append_argument_text(buffer, buffer_size, offset, " ")) {
    return 0;
  }
  return append_argument_text(buffer, buffer_size, offset, argument);
}

static int append_msvc_link_arguments(char *buffer, size_t buffer_size,
                                      size_t *offset,
                                      const CompilerOptions *options) {
  if (!options) {
    return 1;
  }

  for (size_t i = 0; i < options->link_argument_count; i++) {
    if (!append_msvc_link_argument(buffer, buffer_size, offset,
                                   options->link_arguments[i])) {
      return 0;
    }
  }

  return 1;
}

static int run_system_command(const char *command) {
  if (!command || command[0] == '\0') {
    return 0;
  }
  return system(command);
}

static int windows_tool_exists(const char *tool_name) {
  return mettle_find_executable(tool_name);
}

static int write_internal_startup_object(const char *path, int profile_runtime,
                                         int stack_trace_init,
                                         int main_wants_argc_argv) {
  return binary_write_program_startup_object(path, profile_runtime,
                                             stack_trace_init,
                                             main_wants_argc_argv);
}

static int mettle_link_internal(const char **object_paths,
                                  const unsigned char *object_is_runtime_default,
                                  size_t object_count,
                                  const char *executable_filename,
                                  int include_shell32,
                                  const CompilerOptions *options) {
  int want_shared =
      options && options->shared_output ? 1 : 0;
  LinkResolutionOptions resolution_options = {
      .entry_symbol_name = want_shared ? NULL : "mettle_start",
      .section_alignment = 16u,
      .allow_unresolved_externals = 1,
      .object_is_runtime_default = object_is_runtime_default,
      .keep_all_sections = options && options->live};
  LinkResolution *resolution = NULL;
  PeEmissionOptions emission_options = {0};
  StringList import_library_paths = {0};
  StringList import_dll_names = {0};
  char *error_message = NULL;
  int result = 1;

  if (!object_paths || object_count == 0u || !executable_filename) {
    fprintf(stderr, "Error: Missing inputs for internal linker\n");
    return 1;
  }

  if (!collect_internal_link_imports(options, include_shell32,
                                     &import_library_paths, &import_dll_names,
                                     &error_message)) {
    fprintf(stderr, "Error: %s\n",
            error_message ? error_message
                          : "Failed to prepare internal linker imports");
    free(error_message);
    string_list_destroy(&import_library_paths);
    string_list_destroy(&import_dll_names);
    return 1;
  }

  if (!link_resolution_build(object_paths, object_count, &resolution_options,
                             &resolution, &error_message)) {
    if (link_error_is_unresolved_report(error_message)) {
      fprintf(stderr, "Error: %s\n", error_message);
    } else {
      fprintf(stderr, "Error: Internal linker symbol resolution failed: %s\n",
              error_message ? error_message : "unknown error");
    }
    goto cleanup;
  }

  if (options && options->windows_subsystem) {
    emission_options.subsystem = 2u;
  }
  if (mtlc_target()->image_base_set) {
    if (mtlc_target()->image_base % 0x10000u) {
      fprintf(stderr,
              "Error: --image-base 0x%llx is not 64K-aligned; a PE image must "
              "load on a 0x10000 boundary\n",
              (unsigned long long)mtlc_target()->image_base);
      goto cleanup;
    }
    emission_options.image_base = mtlc_target()->image_base;
  }
  emission_options.import_library_paths =
      (const char **)import_library_paths.items;
  emission_options.import_library_count = import_library_paths.count;
  emission_options.import_dll_names = (const char **)import_dll_names.items;
  emission_options.import_dll_count = import_dll_names.count;
  if (want_shared) {
    emission_options.produce_shared_library = 1;
    emission_options.dll_name =
        options && options->soname ? options->soname : NULL;
  }
  if (!pe_emit_executable(resolution, executable_filename, &emission_options,
                          &error_message)) {
    if (link_error_is_unresolved_report(error_message)) {
      fprintf(stderr, "Error: %s\n", error_message);
    } else {
      fprintf(stderr, "Error: Internal linker PE emission failed: %s\n",
              error_message ? error_message : "unknown error");
    }
    goto cleanup;
  }
  if (options && options->live) {
    live_write_file_list(executable_filename, options->input_filename);
  }
  if (options && options->live &&
      !live_write_state(resolution,
                        emission_options.image_base
                            ? emission_options.image_base
                            : 0x140000000ull,
                        executable_filename, &error_message)) {
    fprintf(stderr, "Error: %s\n",
            error_message ? error_message : "Failed to write the live state");
    remove(executable_filename);
    goto cleanup;
  }

  result = 0;

cleanup:
  free(error_message);
  string_list_destroy(&import_library_paths);
  string_list_destroy(&import_dll_names);
  link_resolution_destroy(resolution);
  return result;
}

static int mettle_link_object_with_gcc(const char *object_filename,
                                        const char *executable_filename,
                                        const char *const *runtime_objects,
                                        size_t runtime_object_count,
                                        const CompilerOptions *options) {
  size_t link_argument_count = options ? options->link_argument_count : 0u;
  size_t capacity = 24u + runtime_object_count + link_argument_count;
  const char **arguments = calloc(capacity, sizeof(*arguments));
  size_t count = 0u;
  int result;
  if (!arguments) {
    fprintf(stderr, "Error: Failed to allocate GCC arguments\n");
    return 1;
  }

  arguments[count++] = "gcc";
  arguments[count++] = "-nostdlib";
  arguments[count++] = "-nostartfiles";
  arguments[count++] = "-nodefaultlibs";
  arguments[count++] = "-Wl,--disable-runtime-pseudo-reloc";
  arguments[count++] = "-Wl,-e,mettle_start,--gc-sections";
  if (options && options->windows_subsystem) {
    arguments[count++] = "-Wl,--subsystem,windows";
  }
  arguments[count++] = object_filename;
  for (size_t i = 0; i < runtime_object_count; i++) {
    if (runtime_objects[i] && runtime_objects[i][0]) {
      arguments[count++] = runtime_objects[i];
    }
  }
  arguments[count++] = "-o";
  arguments[count++] = executable_filename;
  arguments[count++] = "-lkernel32";
  arguments[count++] = "-luser32";
  arguments[count++] = "-lgdi32";
  arguments[count++] = "-ladvapi32";
  arguments[count++] = "-lws2_32";
  arguments[count++] = "-lwinmm";
  if (options) {
    for (size_t i = 0; i < options->link_argument_count; i++) {
      if (options->link_arguments[i] && options->link_arguments[i][0]) {
        arguments[count++] = options->link_arguments[i];
      }
    }
  }
  arguments[count] = NULL;

  result = mettle_run_process("gcc", arguments);
  free(arguments);
  if (result != 0) {
    fprintf(stderr, "Warning: GCC object link step failed\n");
    return 1;
  }
  return 0;
}

static int mettle_link_object_with_link(const char *object_filename,
                                          const char *executable_filename,
                                          const char *const *runtime_objects,
                                          size_t runtime_object_count,
                                          const CompilerOptions *options) {
  size_t link_len = strlen(object_filename) + strlen(executable_filename) + 320;
  for (size_t i = 0; i < runtime_object_count; i++) {
    if (runtime_objects[i] && runtime_objects[i][0] != '\0') {
      link_len += strlen(runtime_objects[i]) + 16;
    }
  }
  if (options) {
    for (size_t i = 0; i < options->link_argument_count; i++) {
      if (options->link_arguments[i]) {
        link_len += strlen(options->link_arguments[i]) + 16;
      }
    }
  }

  char *link_command = malloc(link_len);
  if (!link_command) {
    fprintf(stderr, "Error: Failed to allocate MSVC link command\n");
    return 1;
  }

  size_t offset = 0;
  if (!append_argument_text(
          link_command, link_len, &offset,
          (options && options->windows_subsystem)
              ? "link.exe /nologo /nodefaultlib /entry:mettle_start "
                "/subsystem:windows /out:"
              : "link.exe /nologo /nodefaultlib /entry:mettle_start "
                "/subsystem:console /out:") ||
      !append_quoted_argument(link_command, link_len, &offset,
                              executable_filename) ||
      !append_argument_text(link_command, link_len, &offset, " ") ||
      !append_quoted_argument(link_command, link_len, &offset, object_filename)) {
    free(link_command);
    fprintf(stderr, "Error: Failed to build MSVC object link command\n");
    return 1;
  }
  for (size_t i = 0; i < runtime_object_count; i++) {
    if (!runtime_objects[i] || runtime_objects[i][0] == '\0') {
      continue;
    }
    if (!append_argument_text(link_command, link_len, &offset, " ") ||
        !append_quoted_argument(link_command, link_len, &offset,
                                runtime_objects[i])) {
      free(link_command);
      fprintf(stderr, "Error: Failed to build MSVC object link command\n");
      return 1;
    }
  }
  if (!append_argument_text(link_command, link_len, &offset,
                             " kernel32.lib") ||
      !append_msvc_link_arguments(link_command, link_len, &offset, options)) {
    free(link_command);
    fprintf(stderr, "Error: Failed to build MSVC object link command\n");
    return 1;
  }

  int result = run_system_command(link_command);
  free(link_command);
  if (result != 0) {
    fprintf(stderr, "Warning: MSVC object link step failed\n");
    return 1;
  }
  return 0;
}

typedef enum {
  RUNTIME_OBJECT_FREESTANDING,
  RUNTIME_OBJECT_CRASH,
  RUNTIME_OBJECT_ATOMICS,
  RUNTIME_OBJECT_PROFILE,
  RUNTIME_OBJECT_DEBUG,
  RUNTIME_OBJECT_SAFETY,
  RUNTIME_OBJECT_TRACE,
  RUNTIME_OBJECT_SWAP,
  RUNTIME_OBJECT_LIVE,
  RUNTIME_OBJECT_STRING,
  RUNTIME_OBJECT_TRACY_HELPERS,
  RUNTIME_OBJECT_PARALLEL,
  RUNTIME_OBJECT_COUNT
} RuntimeObjectKind;

typedef struct {
  const char *stem;
  const char *label;
  int (*needed)(const char *);
} RuntimeObjectSpec;

static const RuntimeObjectSpec RUNTIME_OBJECT_SPECS[RUNTIME_OBJECT_COUNT] = {
    [RUNTIME_OBJECT_FREESTANDING] = {"freestanding", "freestanding", NULL},
    [RUNTIME_OBJECT_CRASH] = {"crash_handler", "crash-handler",
                              object_needs_crash_handler},
    [RUNTIME_OBJECT_ATOMICS] = {"atomics", "atomics", object_needs_atomics},
    [RUNTIME_OBJECT_PROFILE] = {"profile", "profile",
                                object_needs_profile_runtime},
    [RUNTIME_OBJECT_DEBUG] = {"debug", "debug", object_needs_debug_runtime},
    [RUNTIME_OBJECT_SAFETY] = {"safety", "safety", object_needs_safety_runtime},
    [RUNTIME_OBJECT_TRACE] = {"trace", "trace", object_needs_trace_runtime},
    [RUNTIME_OBJECT_SWAP] = {"swap", "swap", object_needs_swap_runtime},
    [RUNTIME_OBJECT_LIVE] = {"live", "live", object_needs_live_runtime},
    [RUNTIME_OBJECT_STRING] = {"string", "string", object_needs_string_runtime},
    [RUNTIME_OBJECT_PARALLEL] = {"parallel", "parallel",
                                 object_needs_parallel_runtime},
    [RUNTIME_OBJECT_TRACY_HELPERS] = {"tracy_helpers", "Tracy helpers",
                                      object_needs_tracy_helpers},
};

typedef struct {
  const char *object_filename;
  const char *executable_filename;
  const char *runtime_directory;
  const CompilerOptions *options;
  LinkerMode linker_mode;
  int has_gcc;
  int has_link;
  int want_shared;
  int profile_runtime;
  int needed[RUNTIME_OBJECT_COUNT];
  char *gcc_path[RUNTIME_OBJECT_COUNT];
  char *msvc_path[RUNTIME_OBJECT_COUNT];
  const char *freestanding_object;
} LinkPlan;

typedef enum {
  LINK_OBJECT_ANY,
  LINK_OBJECT_SKIP_MISSING,
  LINK_OBJECT_REQUIRED
} LinkObjectPolicy;

typedef struct {
  RuntimeObjectKind kind;
  int gcc_only;
  LinkObjectPolicy policy;
} LinkObjectRequest;

typedef struct {
  const char **paths;
  unsigned char *is_default;
  size_t count;
} LinkObjectList;

static const LinkObjectRequest LINK_INTERNAL_REQUESTS[] = {
    {RUNTIME_OBJECT_CRASH, 0, LINK_OBJECT_ANY},
    {RUNTIME_OBJECT_ATOMICS, 0, LINK_OBJECT_ANY},
    {RUNTIME_OBJECT_PROFILE, 0, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_DEBUG, 0, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_SAFETY, 0, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_TRACE, 0, LINK_OBJECT_SKIP_MISSING},
    {RUNTIME_OBJECT_SWAP, 0, LINK_OBJECT_ANY},
    {RUNTIME_OBJECT_LIVE, 0, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_STRING, 0, LINK_OBJECT_ANY},
    {RUNTIME_OBJECT_TRACY_HELPERS, 0, LINK_OBJECT_ANY},
    {RUNTIME_OBJECT_PARALLEL, 0, LINK_OBJECT_ANY},
};

static const LinkObjectRequest LINK_GCC_REQUESTS[] = {
    {RUNTIME_OBJECT_FREESTANDING, 1, LINK_OBJECT_ANY},
    {RUNTIME_OBJECT_CRASH, 1, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_ATOMICS, 1, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_PROFILE, 1, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_STRING, 0, LINK_OBJECT_ANY},
    {RUNTIME_OBJECT_SWAP, 0, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_LIVE, 0, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_SAFETY, 1, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_DEBUG, 1, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_TRACY_HELPERS, 0, LINK_OBJECT_ANY},
    {RUNTIME_OBJECT_PARALLEL, 0, LINK_OBJECT_ANY},
};

static const LinkObjectRequest LINK_MSVC_REQUESTS[] = {
    {RUNTIME_OBJECT_FREESTANDING, 0, LINK_OBJECT_ANY},
    {RUNTIME_OBJECT_CRASH, 0, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_ATOMICS, 0, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_PROFILE, 0, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_STRING, 0, LINK_OBJECT_ANY},
    {RUNTIME_OBJECT_SWAP, 0, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_LIVE, 0, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_TRACE, 0, LINK_OBJECT_SKIP_MISSING},
    {RUNTIME_OBJECT_SAFETY, 0, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_DEBUG, 0, LINK_OBJECT_REQUIRED},
    {RUNTIME_OBJECT_TRACY_HELPERS, 0, LINK_OBJECT_ANY},
    {RUNTIME_OBJECT_PARALLEL, 0, LINK_OBJECT_ANY},
};

static const char *link_plan_pick(const LinkPlan *plan,
                                  RuntimeObjectKind kind) {
  return (_access(plan->msvc_path[kind], 0) == 0) ? plan->msvc_path[kind]
                                                  : plan->gcc_path[kind];
}

static void link_plan_release(LinkPlan *plan) {
  for (int i = 0; i < RUNTIME_OBJECT_COUNT; i++) {
    free(plan->gcc_path[i]);
    free(plan->msvc_path[i]);
  }
}

static int link_plan_build_paths(LinkPlan *plan) {
  for (int i = 0; i < RUNTIME_OBJECT_COUNT; i++) {
    char filename[128];
    snprintf(filename, sizeof(filename), "%s.o", RUNTIME_OBJECT_SPECS[i].stem);
    plan->gcc_path[i] = join_paths(plan->runtime_directory, filename);
    snprintf(filename, sizeof(filename), "%s.obj",
             RUNTIME_OBJECT_SPECS[i].stem);
    plan->msvc_path[i] = join_paths(plan->runtime_directory, filename);
    if (!plan->gcc_path[i] || !plan->msvc_path[i]) {
      return 0;
    }
  }
  return 1;
}

static void link_plan_survey(LinkPlan *plan) {
  for (int i = 0; i < RUNTIME_OBJECT_COUNT; i++) {
    plan->needed[i] = RUNTIME_OBJECT_SPECS[i].needed
                          ? RUNTIME_OBJECT_SPECS[i].needed(
                                plan->object_filename)
                          : 1;
  }
  if (plan->profile_runtime) {
    plan->needed[RUNTIME_OBJECT_PROFILE] = 1;
  }
  if (plan->options && plan->options->debug_hooks) {
    plan->needed[RUNTIME_OBJECT_DEBUG] = 1;
  }
  if (plan->needed[RUNTIME_OBJECT_LIVE]) {
    plan->needed[RUNTIME_OBJECT_ATOMICS] = 1;
    plan->needed[RUNTIME_OBJECT_SAFETY] = 1;
    plan->needed[RUNTIME_OBJECT_SWAP] = 1;
    plan->needed[RUNTIME_OBJECT_STRING] = 1;
    plan->needed[RUNTIME_OBJECT_PARALLEL] = 1;
  }
  if (plan->needed[RUNTIME_OBJECT_PROFILE] ||
      plan->needed[RUNTIME_OBJECT_SAFETY] ||
      plan->needed[RUNTIME_OBJECT_LIVE]) {
    plan->needed[RUNTIME_OBJECT_CRASH] = 1;
  }
}

static int link_plan_validate(LinkPlan *plan) {
  if (!plan->object_filename || !plan->executable_filename ||
      !plan->runtime_directory) {
    fprintf(stderr, "Error: Missing build inputs for executable generation\n");
    return 0;
  }
  if (plan->want_shared && plan->linker_mode != LINKER_MODE_INTERNAL &&
      plan->linker_mode != LINKER_MODE_AUTO) {
    fprintf(stderr,
            "Error: DLL emission requires --linker internal; external linkers "
            "cannot emit a Mettle DLL\n");
    return 0;
  }
  plan->has_gcc = (plan->linker_mode == LINKER_MODE_AUTO ||
                   plan->linker_mode == LINKER_MODE_GCC)
                      ? windows_tool_exists("gcc")
                      : 0;
  plan->has_link = (plan->linker_mode == LINKER_MODE_AUTO ||
                    plan->linker_mode == LINKER_MODE_MSVC)
                       ? windows_tool_exists("link.exe")
                       : 0;
  if (plan->linker_mode == LINKER_MODE_GCC && !plan->has_gcc) {
    fprintf(stderr,
            "Error: gcc was requested with --linker gcc but was not found.\n");
    return 0;
  }
  if (plan->linker_mode == LINKER_MODE_MSVC && !plan->has_link) {
    fprintf(stderr,
            "Error: link.exe was requested with --linker msvc but was not found.\n");
    return 0;
  }
  return 1;
}

static int link_plan_prepare(LinkPlan *plan) {
  if (!link_plan_build_paths(plan)) {
    fprintf(stderr, "Error: Failed to allocate build paths\n");
    return 0;
  }
  link_plan_survey(plan);
  if (compiler_options_use_tracy(plan->options)) {
    fprintf(stderr,
            "Error: --tracy cannot use the external TracyClient in owned "
            "runtime mode because it requires a C++ runtime. Use "
            "--profile-runtime instead.\n");
    return 0;
  }
  plan->freestanding_object = link_plan_pick(plan, RUNTIME_OBJECT_FREESTANDING);
  if (_access(plan->freestanding_object, 0) != 0) {
    fprintf(stderr,
            "Error: Required freestanding runtime object not found in '%s'\n",
            plan->runtime_directory);
    return 0;
  }
  if (plan->needed[RUNTIME_OBJECT_TRACY_HELPERS] &&
      _access(link_plan_pick(plan, RUNTIME_OBJECT_TRACY_HELPERS), 0) != 0) {
    fprintf(stderr,
            "Error: Program references Tracy helpers but bundled stub "
            "object not found in '%s'\n",
            plan->runtime_directory);
    return 0;
  }
  return 1;
}

static int link_collect_objects(const LinkPlan *plan,
                                const LinkObjectRequest *requests,
                                size_t request_count, LinkObjectList *list) {
  for (size_t i = 0u; i < request_count; i++) {
    const LinkObjectRequest *request = &requests[i];
    const char *path = NULL;
    if (!plan->needed[request->kind]) {
      continue;
    }
    path = request->gcc_only ? plan->gcc_path[request->kind]
                             : link_plan_pick(plan, request->kind);
    if (request->policy != LINK_OBJECT_ANY && _access(path, 0) != 0) {
      if (request->policy == LINK_OBJECT_SKIP_MISSING) {
        continue;
      }
      fprintf(stderr, "Error: Bundled %s runtime object not found in '%s'\n",
              RUNTIME_OBJECT_SPECS[request->kind].label,
              plan->runtime_directory);
      return 0;
    }
    if (list->is_default) {
      list->is_default[list->count] = 1u;
    }
    list->paths[list->count++] = path;
  }
  return 1;
}

static int link_internal_prepare_startup(const LinkPlan *plan,
                                         char **startup_object) {
  int fatal = plan->linker_mode == LINKER_MODE_INTERNAL ||
              (!plan->has_gcc && !plan->has_link);
  if (plan->want_shared) {
    return 1;
  }
  *startup_object =
      replace_extension(plan->executable_filename, ".startup.obj");
  if (!*startup_object) {
    fputs(fatal ? "Error: Failed to allocate internal-linker startup object "
                  "path\n"
                : "Warning: Failed to allocate internal-linker startup object "
                  "path, falling back to external linkers\n",
          stderr);
    return fatal ? -1 : 0;
  }
  if (write_internal_startup_object(
          *startup_object, plan->profile_runtime,
          compiler_options_install_crash_handler(plan->options),
          plan->options && plan->options->main_wants_argc_argv ? 1 : 0) != 0) {
    fputs(fatal ? "Error: Failed to generate internal-linker startup object\n"
                : "Warning: Failed to generate internal-linker startup object, "
                  "falling back to external linkers\n",
          stderr);
    return fatal ? -1 : 0;
  }
  return 1;
}

static void link_internal_report(const LinkPlan *plan, int linked) {
  if (linked || plan->linker_mode == LINKER_MODE_INTERNAL) {
    return;
  }
  if (!plan->has_gcc && !plan->has_link) {
    fprintf(stderr,
            "Error: Internal linker failed and no external fallback linker is "
            "available.\n");
    return;
  }
  fprintf(stderr,
          "Warning: Internal linker failed in auto mode, falling back to "
          "external linkers\n");
}

static int link_internal_assemble(const LinkPlan *plan, LinkObjectList *list,
                                  size_t capacity, char *startup_object) {
  if (!plan->want_shared) {
    list->paths[list->count++] = startup_object;
  }
  list->is_default[list->count] = 1u;
  list->paths[list->count++] = plan->freestanding_object;
  list->paths[list->count++] = plan->object_filename;
  if (!link_collect_objects(plan, LINK_INTERNAL_REQUESTS,
                            sizeof(LINK_INTERNAL_REQUESTS) /
                                sizeof(LINK_INTERNAL_REQUESTS[0]),
                            list)) {
    return 0;
  }
  if (!append_internal_link_object_args(plan->options, list->paths, capacity,
                                        &list->count)) {
    fprintf(stderr, "Error: Too many internal-linker object arguments\n");
    return 0;
  }
  return 1;
}

static int link_build_internal(const LinkPlan *plan, int *build_result) {
  size_t capacity = RUNTIME_OBJECT_COUNT + 2u +
                    (plan->options ? plan->options->link_argument_count : 0u);
  const char **paths = calloc(capacity, sizeof(const char *));
  unsigned char *is_default = calloc(capacity, 1u);
  char *startup_object = NULL;
  LinkObjectList list = {NULL, NULL, 0u};
  int ready = 0;
  int stop = 1;

  if (!paths || !is_default) {
    fprintf(stderr, "Error: Failed to allocate internal-linker object list\n");
    goto done;
  }
  ready = link_internal_prepare_startup(plan, &startup_object);
  if (ready < 0) {
    goto done;
  }
  list.paths = paths;
  list.is_default = is_default;
  if (ready > 0) {
    int linked = 0;
    if (!link_internal_assemble(plan, &list, capacity, startup_object)) {
      goto done;
    }
    linked = mettle_link_internal(paths, is_default, list.count,
                                  plan->executable_filename, 0,
                                  plan->options) == 0;
    if (linked) {
      *build_result = 0;
      g_link_output_ownership_verified = 1;
    }
    link_internal_report(plan, linked);
  }
  stop = plan->want_shared || *build_result == 0 ||
         plan->linker_mode == LINKER_MODE_INTERNAL ||
         (!plan->has_gcc && !plan->has_link);

done:
  if (startup_object) {
    if (ready > 0) {
      _unlink(startup_object);
    }
    free(startup_object);
  }
  free(paths);
  free(is_default);
  return stop;
}

typedef int (*ExternalLinkFn)(const char *, const char *, const char *const *,
                              size_t, const CompilerOptions *);

static int link_build_external(const LinkPlan *plan,
                               const LinkObjectRequest *requests,
                               size_t request_count,
                               const char *startup_object,
                               ExternalLinkFn link_fn) {
  const char *objects[RUNTIME_OBJECT_COUNT + 1u] = {0};
  LinkObjectList list = {objects, NULL, 0u};
  list.paths[list.count++] = startup_object;
  if (!link_collect_objects(plan, requests, request_count, &list)) {
    return -1;
  }
  return link_fn(plan->object_filename, plan->executable_filename, objects,
                 list.count, plan->options) == 0;
}

static int mettle_link_object_file(const char *object_filename,
                                   const char *executable_filename,
                                   const char *runtime_directory,
                                   const CompilerOptions *options) {
  LinkPlan plan = {0};
  char *external_startup_object = NULL;
  int build_result = 1;

  plan.object_filename = object_filename;
  plan.executable_filename = executable_filename;
  plan.runtime_directory = runtime_directory;
  plan.options = options;
  plan.linker_mode = options ? options->linker_mode : LINKER_MODE_AUTO;
  plan.want_shared = options && options->shared_output ? 1 : 0;
  plan.profile_runtime =
      options && (compiler_options_use_profile_runtime(options) ||
                  options->pgo_gen)
          ? 1
          : 0;

  if (!link_plan_validate(&plan) || !link_plan_prepare(&plan)) {
    goto cleanup;
  }
  if ((plan.linker_mode == LINKER_MODE_INTERNAL ||
       plan.linker_mode == LINKER_MODE_AUTO) &&
      link_build_internal(&plan, &build_result)) {
    goto cleanup;
  }
  if ((plan.has_gcc && plan.linker_mode != LINKER_MODE_MSVC) ||
      (plan.has_link && plan.linker_mode != LINKER_MODE_GCC)) {
    external_startup_object =
        replace_extension(executable_filename, ".external-startup.obj");
    if (!external_startup_object ||
        write_internal_startup_object(
            external_startup_object, plan.profile_runtime,
            compiler_options_install_crash_handler(options),
            options && options->main_wants_argc_argv ? 1 : 0) != 0) {
      fprintf(stderr,
              "Error: Failed to generate external-linker startup object\n");
      goto cleanup;
    }
  }
  if (plan.has_gcc && plan.linker_mode != LINKER_MODE_MSVC) {
    int linked = link_build_external(
        &plan, LINK_GCC_REQUESTS,
        sizeof(LINK_GCC_REQUESTS) / sizeof(LINK_GCC_REQUESTS[0]),
        external_startup_object, mettle_link_object_with_gcc);
    if (linked > 0) {
      build_result = 0;
    }
    if (linked != 0) {
      goto cleanup;
    }
  }
  if (plan.has_link && plan.linker_mode != LINKER_MODE_GCC) {
    int linked = link_build_external(
        &plan, LINK_MSVC_REQUESTS,
        sizeof(LINK_MSVC_REQUESTS) / sizeof(LINK_MSVC_REQUESTS[0]),
        external_startup_object, mettle_link_object_with_link);
    if (linked > 0) {
      build_result = 0;
    }
    if (linked != 0) {
      goto cleanup;
    }
  }
  fprintf(stderr,
          "Error: Failed to link executable with the available linker backends\n");

cleanup:
  if (external_startup_object) {
    _unlink(external_startup_object);
  }
  free(external_startup_object);
  link_plan_release(&plan);
  return build_result;
}
#endif

static int add_import_directory(CompilerOptions *options, const char *path) {
  if (!options || !path || path[0] == '\0') {
    return 0;
  }

  size_t next_count = options->import_directory_count + 1;
  const char **grown = realloc((void *)options->import_directories,
                               next_count * sizeof(const char *));
  if (!grown) {
    return 0;
  }

  grown[options->import_directory_count] = path;
  options->import_directories = grown;
  options->import_directory_count = next_count;
  return 1;
}

static int add_string_option(const char ***list, size_t *count,
                             const char *value) {
  const char **grown = NULL;

  if (!value || value[0] == '\0') {
    return 0;
  }
  grown = realloc((void *)*list, (*count + 1u) * sizeof(const char *));
  if (!grown) {
    return 0;
  }
  grown[*count] = value;
  *list = grown;
  *count += 1u;
  return 1;
}

#ifndef _WIN32
static int library_is_libc(const char *name) {
  const char *base = strrchr(name, '/');
  base = base ? base + 1 : name;
  if (base[0] == ':') {
    base++;
  }
  return strcmp(base, "c") == 0 || strncmp(base, "libc.so", 7) == 0;
}

static int bind_libc_for_dlopen(CompilerOptions *options,
                                const char *object_path) {
  if (!host_target_is_elf() ||
      !object_needs_runtime_object(object_path, "dlopen")) {
    return 1;
  }
  for (size_t i = 0; i < options->shared_library_count; i++) {
    if (library_is_libc(options->shared_libraries[i])) {
      return 1;
    }
  }
  return add_string_option(&options->shared_libraries,
                           &options->shared_library_count, ":libc.so.6");
}
#endif

static const char *mettle_riscv_loader(void) {
  unsigned abi = mtlc_target_riscv_float_abi();
  if (mtlc_target()->code_bits == 64) {
    return abi == 64 ? "/lib/ld-linux-riscv64-lp64d.so.1"
           : abi == 0 ? "/lib/ld-linux-riscv64-lp64.so.1"
                      : NULL;
  }
  return abi == 64 ? "/lib/ld-linux-riscv32-ilp32d.so.1"
         : abi == 0 ? "/lib/ld-linux-riscv32-ilp32.so.1"
                    : NULL;
}

static int mettle_link_riscv_linux(const CompilerOptions *options,
                                   const char *executable_filename) {
  char error[2048] = {0};
  int linked;
  RiscvHostedDynamic dynamic;
  if (options->shared_output &&
      (options->export_dynamic || options->runpath_count > 0u ||
       options->dynamic_linker)) {
    fprintf(stderr,
            "Error: --export-dynamic, --rpath and --dynamic-linker shape a "
            "program that ld.so loads; a %s library built with --shared "
            "takes none of them\n",
            mtlc_target()->triple);
    return 1;
  }
  if (options->runpath_count > 1u) {
    fprintf(stderr, "Error: give %s one --rpath\n", mtlc_target()->triple);
    return 1;
  }
  memset(&dynamic, 0, sizeof(dynamic));
  dynamic.shared = options->shared_output;
  dynamic.export_dynamic = options->export_dynamic;
  dynamic.soname = options->soname;
  dynamic.interp = options->dynamic_linker ? options->dynamic_linker
                                           : mettle_riscv_loader();
  dynamic.runpath = options->runpath_count ? options->runpaths[0] : NULL;
  if (dynamic.shared && !dynamic.soname) {
    dynamic.soname = mettle_path_base(executable_filename);
  }
  linked = riscv_hosted_link(
      options->output_filename, executable_filename, options->link_arguments,
      options->link_argument_count,
      mtlc_target()->image_base_set ? mtlc_target()->image_base : 0,
      !mettle_elf_keep_symbols(options), options->pie, &dynamic, error,
      sizeof(error));
  g_link_output_ownership_verified = 1;
  linked = linked && riscv_image_annotate(executable_filename, error,
                                          sizeof(error));
  if (!linked) {
    fprintf(stderr, "Error: RISC-V link failed: %s\n",
            error[0] ? error : "unknown error");
    return 1;
  }
  return 0;
}

static int mettle_link_built_executable(CompilerOptions *options,
                                        const char *executable_filename,
                                        const char *runtime_directory) {
  if (mtlc_target_is_riscv_linux(mtlc_target())) {
    return mettle_link_riscv_linux(options, executable_filename);
  }
#ifndef _WIN32
  if (!bind_libc_for_dlopen(options, options->output_filename)) {
    return 1;
  }
  return mettle_link_elf_executable(options->output_filename,
                                    executable_filename, options,
                                    runtime_directory);
#else
  return mettle_link_object_file(options->output_filename, executable_filename,
                                 runtime_directory, options);
#endif
}

static int add_link_argument(CompilerOptions *options, const char *argument) {
  if (!options || !argument || argument[0] == '\0') {
    return 0;
  }

  size_t next_count = options->link_argument_count + 1;
  const char **grown = realloc((void *)options->link_arguments,
                               next_count * sizeof(const char *));
  if (!grown) {
    return 0;
  }

  grown[options->link_argument_count] = argument;
  options->link_arguments = grown;
  options->link_argument_count = next_count;
  return 1;
}

static int mettle_riscv_linux_archives(CompilerOptions *options) {
  char error[1024];
  size_t i;
  if (!mtlc_target_is_riscv_linux(mtlc_target())) {
    return 0;
  }
  for (i = 0; i < options->shared_library_count; i++) {
    char *path = riscv_hosted_find_archive(
        options->shared_libraries[i], options->library_search_paths,
        options->library_search_path_count, error, sizeof(error));
    if (!path) {
      fprintf(stderr, "Error: %s\n", error);
      return 1;
    }
    if (!add_link_argument(options, path)) {
      free(path);
      fprintf(stderr, "Error: out of memory\n");
      return 1;
    }
  }
  options->shared_library_count = 0;
  return 0;
}

static int detect_gpu_sm_count(void) {
  const GpuDetectResult *local = gpu_detect_local();
  if (!local->available || local->device_count <= 0) return 0;
  int count = local->devices[0].multiprocessor_count;
  return count > 0 && count < 100000 ? count : 0;
}

static long long ptxas_bytes_before(const char *line, const char *label) {
  const char *found = strstr(line, label);
  if (!found) return -1;
  const char *cursor = found;
  while (cursor > line && cursor[-1] == ' ') cursor--;
  const char *end = cursor;
  while (cursor > line && cursor[-1] >= '0' && cursor[-1] <= '9') cursor--;
  if (cursor == end) return -1;
  return atoll(cursor);
}

static int function_holds_tiles(const IRFunction *function) {
  for (size_t i = 0; function && i < function->instruction_count; i++) {
    const IRInstruction *in = &function->instructions[i];
    if (in->op == IR_OP_ADDRESS_SPACE_ALLOC &&
        ir_tile_operand_is_tile(in->value_type)) {
      return 1;
    }
  }
  return 0;
}

static int program_tile_kernel(const IRProgram *program, const char *name) {
  for (size_t i = 0; program && name && i < program->function_count; i++) {
    const IRFunction *function = program->functions[i];
    if (function && function->name && strcmp(function->name, name) == 0) {
      return function_holds_tiles(function);
    }
  }
  return 0;
}

static int program_holds_tile_kernels(const IRProgram *program) {
  for (size_t i = 0; program && i < program->function_count; i++) {
    if (program->functions[i] && program->functions[i]->is_kernel &&
        function_holds_tiles(program->functions[i])) {
      return 1;
    }
  }
  return 0;
}

static int confirm_tile_residency(const IRProgram *program,
                                  const char *ptx_path, const char *arch,
                                  const char *source) {
  char cubin[512];
  char command[1200];
  char line[512];
  char entry[256] = {0};
  int ok = 1;
  if (!program_holds_tile_kernels(program)) {
    return 1;
  }
  if (!gpu_detect_ptxas_version()) {
    fprintf(stderr,
            "note: the register tiles in '%s' are unconfirmed: ptxas is not "
            "on PATH, so nothing checked that the assembler kept them in "
            "registers\n",
            source ? source : "?");
    return 1;
  }
  char real_arch[64];
  snprintf(real_arch, sizeof(real_arch), "%s", arch ? arch : "sm_121a");
  if (strncmp(real_arch, "compute_", 8) == 0) {
    snprintf(real_arch, sizeof(real_arch), "sm_%s", (arch ? arch : "") + 8);
  }
  snprintf(cubin, sizeof(cubin), "%s.tiles.cubin", ptx_path);
  snprintf(command, sizeof(command), "ptxas -v -arch=%s \"%s\" -o \"%s\" 2>&1",
           real_arch, ptx_path, cubin);
#ifdef _WIN32
  FILE *pipe = _popen(command, "r");
#else
  FILE *pipe = popen(command, "r");
#endif
  if (!pipe) {
    fprintf(stderr,
            "note: the register tiles in '%s' are unconfirmed: ptxas could "
            "not be started\n",
            source ? source : "?");
    return 1;
  }
  while (fgets(line, sizeof(line), pipe)) {
    char name[256];
    if (sscanf(line, " ptxas info : Compiling entry function '%255[^']'",
               name) == 1) {
      snprintf(entry, sizeof(entry), "%s", name);
      continue;
    }
    long long stores = ptxas_bytes_before(line, "bytes spill stores");
    if (stores >= 0 && entry[0] && program_tile_kernel(program, entry)) {
      long long loads = ptxas_bytes_before(line, "bytes spill loads");
      if (stores > 0 || loads > 0) {
        fprintf(stderr,
                "error[G0002]: ptxas spilled kernel '%s' (%lld bytes of spill "
                "stores, %lld of spill loads) and it holds register tiles; "
                "tiles never spill, so shrink a tile or what is live beside it\n"
                "  --> %s\n",
                entry, stores, loads > 0 ? loads : 0, source ? source : "?");
        ok = 0;
      }
    }
  }
#ifdef _WIN32
  _pclose(pipe);
#else
  pclose(pipe);
#endif
  remove(cubin);
  return ok;
}

static int confirm_tier_assembles(const char *ptx_path, const char *arch,
                                  const char *source) {
  char cubin[512];
  char command[1200];
  char line[512];
  char real_arch[64];
  int status;
  if (!gpu_detect_ptxas_version()) {
    fprintf(stderr,
            "note: tier %s of '%s' is unproven: ptxas is not on PATH, so "
            "nothing assembled it for that target\n",
            arch ? arch : "?", source ? source : "?");
    return 1;
  }
  snprintf(real_arch, sizeof(real_arch), "%s", arch ? arch : "sm_121a");
  if (strncmp(real_arch, "compute_", 8) == 0) {
    snprintf(real_arch, sizeof(real_arch), "sm_%s", (arch ? arch : "") + 8);
  }
  snprintf(cubin, sizeof(cubin), "%s.tier.cubin", ptx_path);
  snprintf(command, sizeof(command), "ptxas -arch=%s \"%s\" -o \"%s\" 2>&1",
           real_arch, ptx_path, cubin);
#ifdef _WIN32
  FILE *pipe = _popen(command, "r");
#else
  FILE *pipe = popen(command, "r");
#endif
  if (!pipe) {
    fprintf(stderr, "note: tier %s of '%s' is unproven: ptxas could not be "
                    "started\n",
            arch ? arch : "?", source ? source : "?");
    return 1;
  }
  while (fgets(line, sizeof(line), pipe)) {
    fputs(line, stderr);
  }
#ifdef _WIN32
  status = _pclose(pipe);
#else
  status = pclose(pipe);
#endif
  remove(cubin);
  if (status != 0) {
    fprintf(stderr,
            "error: ptxas refuses tier %s of '%s'. A kernel whose inline PTX "
            "that target cannot assemble states its floor in its header, "
            "kernel(block = N, needs = sm_NN), and the tier leaves it out\n",
            arch ? arch : "?", source ? source : "?");
    return 0;
  }
  return 1;
}

typedef struct {
  char entry[256];
  int registers;
  int block;
  long long shared_bytes;
  long long spill_stores;
  long long spill_loads;
  long long stack_frame;
  long long register_warp_limit;
  long long warps_per_block;
  long long blocks;
  long long warps;
  const char *limiter;
} PtxasKernel;

static int kernel_block_threads(const IRProgram *program, const char *entry) {
  for (size_t f = 0; program && f < program->function_count; f++) {
    const IRFunction *function = program->functions[f];
    if (function && function->is_kernel && function->name &&
        strcmp(function->name, entry) == 0 && function->kernel_block[0] > 0) {
      return function->kernel_block[0] *
             (function->kernel_block[1] > 0 ? function->kernel_block[1] : 1) *
             (function->kernel_block[2] > 0 ? function->kernel_block[2] : 1);
    }
  }
  return 0;
}

static void ptxas_resident_warps(PtxasKernel *kernel) {
  kernel->register_warp_limit =
      kernel->registers > 0 ? 65536ll / ((long long)kernel->registers * 32)
                            : 48;
  if (kernel->register_warp_limit > 48) kernel->register_warp_limit = 48;
  kernel->warps = kernel->register_warp_limit;
  kernel->limiter =
      kernel->registers > 0 && kernel->register_warp_limit < 48 ? "register"
                                                                : "";
  if (kernel->block <= 0) return;
  kernel->warps_per_block = (kernel->block + 31) / 32;
  kernel->blocks = kernel->warps_per_block > 0
                       ? kernel->register_warp_limit / kernel->warps_per_block
                       : 0;
  if (kernel->blocks > 24) kernel->blocks = 24;
  if (kernel->shared_bytes > 0) {
    long long smem_blocks = 102400ll / kernel->shared_bytes;
    if (smem_blocks < kernel->blocks) {
      kernel->blocks = smem_blocks;
      kernel->limiter = "shared-memory";
    }
  }
  kernel->warps = kernel->blocks * kernel->warps_per_block;
  if (kernel->warps > 48) kernel->warps = 48;
  if (kernel->warps < kernel->register_warp_limit && !*kernel->limiter)
    kernel->limiter = "block";
}

static PtxasKernel *ptxas_measure(const IRProgram *program,
                                  const char *ptx_path, const char *arch,
                                  size_t *count, int *ran, int *status) {
  char cubin[512];
  char command[1200];
  PtxasKernel *kernels = NULL;
  size_t capacity = 0;
  *count = 0;
  *ran = 0;
  *status = 0;
  snprintf(cubin, sizeof(cubin), "%s.occupancy.cubin", ptx_path);
  snprintf(command, sizeof(command), "ptxas -v -arch=%s \"%s\" -o \"%s\" 2>&1",
           arch ? arch : "sm_121a", ptx_path, cubin);
#ifdef _WIN32
  FILE *pipe = _popen(command, "r");
#else
  FILE *pipe = popen(command, "r");
#endif
  if (!pipe) {
    return NULL;
  }
  *ran = 1;
  char line[512];
  char entry[256] = {0};
  long long entry_smem = 0;
  long long spill_stores = 0;
  long long spill_loads = 0;
  long long stack_frame = 0;
  while (fgets(line, sizeof(line), pipe)) {
    char name[256];
    if (sscanf(line, " ptxas info : Compiling entry function '%255[^']'",
               name) == 1) {
      snprintf(entry, sizeof(entry), "%s", name);
      entry_smem = 0;
      spill_stores = 0;
      spill_loads = 0;
      stack_frame = 0;
      continue;
    }
    long long stores = ptxas_bytes_before(line, "bytes spill stores");
    if (stores >= 0) {
      long long loads = ptxas_bytes_before(line, "bytes spill loads");
      long long frame = ptxas_bytes_before(line, "bytes stack frame");
      spill_stores = stores;
      spill_loads = loads > 0 ? loads : 0;
      stack_frame = frame > 0 ? frame : 0;
      continue;
    }
    const char *used = strstr(line, "Used ");
    if (!used || !entry[0]) {
      continue;
    }
    int registers = 0;
    if (sscanf(used, "Used %d registers", &registers) != 1) {
      continue;
    }
    long long smem = ptxas_bytes_before(line, "bytes smem");
    if (smem >= 0) {
      entry_smem = smem;
    }
    if (*count == capacity) {
      size_t grown_capacity = capacity ? capacity * 2 : 8;
      PtxasKernel *grown = realloc(kernels, grown_capacity * sizeof(*grown));
      if (!grown) {
        break;
      }
      kernels = grown;
      capacity = grown_capacity;
    }
    PtxasKernel *kernel = &kernels[(*count)++];
    memset(kernel, 0, sizeof(*kernel));
    snprintf(kernel->entry, sizeof(kernel->entry), "%s", entry);
    kernel->registers = registers;
    kernel->block = kernel_block_threads(program, entry);
    kernel->shared_bytes = entry_smem;
    kernel->spill_stores = spill_stores;
    kernel->spill_loads = spill_loads;
    kernel->stack_frame = stack_frame;
    ptxas_resident_warps(kernel);
    entry[0] = '\0';
  }
#ifdef _WIN32
  *status = _pclose(pipe);
#else
  *status = pclose(pipe);
#endif
  remove(cubin);
  return kernels;
}

static void report_ptx_kernel_occupancy(const PtxasKernel *kernel,
                                        int sm_count) {
  char limiter[40] = "";
  if (*kernel->limiter) {
    snprintf(limiter, sizeof(limiter), ", %s-limited", kernel->limiter);
  }
  if (kernel->block > 0) {
    printf("  %s: %d registers, block %d (%lld warps/block, %lld blocks) -> "
           "%lld/48 resident warps (%lld%%)%s",
           kernel->entry, kernel->registers, kernel->block,
           kernel->warps_per_block, kernel->blocks, kernel->warps,
           kernel->warps * 100 / 48, limiter);
    if (sm_count > 0 && kernel->blocks > 0) {
      printf("; full card = %lld blocks (%d SMs x %lld)",
             (long long)sm_count * kernel->blocks, sm_count, kernel->blocks);
    }
  } else {
    printf("  %s: %d registers -> %lld/48 resident warps (%lld%%)%s",
           kernel->entry, kernel->registers, kernel->warps,
           kernel->warps * 100 / 48, limiter);
    if (sm_count > 0 && kernel->warps > 0) {
      printf("; full card = %lld warps (%d SMs x %lld)",
             (long long)sm_count * kernel->warps, sm_count, kernel->warps);
    }
  }
  if (kernel->spill_stores > 0 || kernel->spill_loads > 0) {
    printf("; SPILLS %lld bytes stored, %lld loaded", kernel->spill_stores,
           kernel->spill_loads);
  } else if (kernel->stack_frame > 0) {
    printf("; %lld byte stack frame", kernel->stack_frame);
  }
  printf("\n");
}

static void report_ptx_occupancy(const IRProgram *program,
                                 const char *ptx_path, const char *arch,
                                 int sm_count, int sm_count_is_local) {
  size_t count = 0;
  int ran = 0;
  int status = 0;
  int any_spill = 0;
  PtxasKernel *kernels =
      ptxas_measure(program, ptx_path, arch, &count, &ran, &status);
  if (!ran) {
    fprintf(stderr, "--report-occupancy: could not run ptxas\n");
    return;
  }
  printf("Occupancy report (%s; upper bound: 64K regs/SM, 48 warps/SM, "
         "100KB smem/SM, allocation unit 1",
         arch ? arch : "sm_121a");
  if (sm_count > 0) {
    printf("; %d SMs, %s", sm_count, sm_count_is_local ? "local GPU" : "--sms");
  }
  printf("):\n");
  for (size_t i = 0; i < count; i++) {
    report_ptx_kernel_occupancy(&kernels[i], sm_count);
    any_spill |= kernels[i].spill_stores > 0 || kernels[i].spill_loads > 0;
  }
  free(kernels);
  if (any_spill) {
    printf("  note: a spilling kernel pays a local-memory round trip per "
           "spilled access; that costs more than the residency above.\n");
  }
  if (!count) {
    fprintf(stderr,
            "--report-occupancy: no ptxas resource report (is ptxas on PATH "
            "and the target '%s' supported?); ptxas exit %d\n",
            arch ? arch : "sm_121a", status);
  }
}

static void explain_ptx_measures(const IRProgram *program,
                                 const char *ptx_path, const char *arch) {
  static const struct {
    const char *limiter;
    const char *words;
  } LIMITERS[] = {{"register", "registers"},
                  {"shared-memory", "shared memory"},
                  {"block", "the block size"}};
  size_t count = 0;
  int ran = 0;
  int status = 0;
  char tool[64];
  PtxasKernel *kernels = NULL;
  if (!ir_explain_device_enabled() || !gpu_detect_ptxas_version() ||
      !gpu_detect_ptxas_supports(arch ? arch : "sm_121a")) {
    return;
  }
  kernels = ptxas_measure(program, ptx_path, arch, &count, &ran, &status);
  snprintf(tool, sizeof(tool), "ptxas %s", gpu_detect_ptxas_version());
  if (count) {
    ir_explain_device_measured_by(tool);
  }
  for (size_t i = 0; i < count; i++) {
    const PtxasKernel *kernel = &kernels[i];
    const char *name = kernel->entry;
    ir_explain_device_set(name, IR_DEVICE_MEASURED_REGISTERS,
                          kernel->registers);
    ir_explain_device_set(name, IR_DEVICE_MEASURED_SPILL_STORES,
                          kernel->spill_stores);
    ir_explain_device_set(name, IR_DEVICE_MEASURED_SPILL_LOADS,
                          kernel->spill_loads);
    ir_explain_device_set(name, IR_DEVICE_MEASURED_STACK_FRAME,
                          kernel->stack_frame);
    ir_explain_device_set(name, IR_DEVICE_MEASURED_SHARED_BYTES,
                          kernel->shared_bytes);
    ir_explain_device_set(name, IR_DEVICE_MEASURED_WARPS, kernel->warps);
    ir_explain_device_set(name, IR_DEVICE_MEASURED_WARP_LIMIT, 48);
    for (size_t l = 0; l < sizeof(LIMITERS) / sizeof(LIMITERS[0]); l++) {
      if (strcmp(kernel->limiter, LIMITERS[l].limiter) == 0) {
        ir_explain_device_limiter(name, LIMITERS[l].words);
      }
    }
    ir_explain_device_resolve_storage(name);
  }
  free(kernels);
}

static int detect_host_gpu_ptx_target(char *out, size_t out_size) {
  return gpu_detect_ptx_target(0, out, out_size);
}

static size_t kernel_decl_base_type(const char *spelling, char *out,
                                    size_t capacity) {
  if (!spelling || !out || capacity == 0) return 0;
  size_t n = 0;
  while (spelling[n] && spelling[n] != '*' && spelling[n] != '[' &&
         spelling[n] != ' ' && n + 1 < capacity) {
    out[n] = spelling[n];
    n++;
  }
  out[n] = 0;
  return n;
}

static void kernel_decl_mark_record(Program *prog, char *wanted,
                                    const char *name) {
  if (!prog || !wanted || !name || !*name) return;
  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    if (!decl || decl->type != AST_STRUCT_DECLARATION || !decl->data) continue;
    StructDeclaration *record = (StructDeclaration *)decl->data;
    if (!record->name || strcmp(record->name, name) != 0 || wanted[i]) continue;
    wanted[i] = 1;
    for (size_t f = 0; f < record->field_count; f++) {
      char base[128];
      if (record->field_types &&
          kernel_decl_base_type(record->field_types[f], base, sizeof(base))) {
        kernel_decl_mark_record(prog, wanted, base);
      }
    }
    return;
  }
}

static int write_kernel_declarations(ASTNode *program, const char *path,
                                     const char *source_name) {
  if (!program || program->type != AST_PROGRAM || !program->data) return 0;
  Program *prog = (Program *)program->data;

  FILE *out = fopen(path, "w");
  if (!out) {
    fprintf(stderr, "Error: could not open '%s' for the kernel declarations\n",
            path);
    return 0;
  }
  fprintf(out,
          "// Generated by `mettle --emit-kernel-decls` from %s.\n"
          "// Import this from the host so `dispatch` checks every launch\n"
          "// against the kernel as it was compiled. Do not edit:\n"
          "// re-emit it whenever the kernels change.\n\n",
          source_name ? source_name : "a GPU module");

  char *wanted = prog->declaration_count
                     ? (char *)calloc(prog->declaration_count, 1)
                     : NULL;
  if (prog->declaration_count && !wanted) {
    fclose(out);
    fprintf(stderr, "Error: out of memory writing the kernel declarations\n");
    return 0;
  }
  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    if (!decl || decl->type != AST_FUNCTION_DECLARATION || !decl->data) continue;
    FunctionDeclaration *fn = (FunctionDeclaration *)decl->data;
    if (!fn->is_kernel || fn->is_extern) continue;
    for (size_t p = 0; p < fn->parameter_count; p++) {
      char base[128];
      if (fn->parameter_types &&
          kernel_decl_base_type(fn->parameter_types[p], base, sizeof(base))) {
        kernel_decl_mark_record(prog, wanted, base);
      }
    }
  }
  size_t records = 0;
  for (size_t i = 0; i < prog->declaration_count; i++) {
    if (!wanted || !wanted[i]) continue;
    StructDeclaration *record = (StructDeclaration *)prog->declarations[i]->data;
    fprintf(out, "struct %s {\n", record->name ? record->name : "record");
    for (size_t f = 0; f < record->field_count; f++) {
      fprintf(out, "  %s: %s;\n",
              record->field_names && record->field_names[f]
                  ? record->field_names[f]
                  : "field",
              record->field_types && record->field_types[f]
                  ? record->field_types[f]
                  : "int64");
    }
    fprintf(out, "}\n\n");
    records++;
  }
  free(wanted);

  size_t written = 0;
  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    if (!decl || decl->type != AST_FUNCTION_DECLARATION || !decl->data) {
      continue;
    }
    FunctionDeclaration *fn = (FunctionDeclaration *)decl->data;
    if (!fn->is_kernel || !fn->name || fn->is_extern) continue;

    fprintf(out, "extern kernel");
    if (fn->kernel_block[0] > 0) {
      if (fn->kernel_block[1] > 1 || fn->kernel_block[2] > 1) {
        fprintf(out, "(block = (%d, %d, %d)", fn->kernel_block[0],
                fn->kernel_block[1] > 0 ? fn->kernel_block[1] : 1,
                fn->kernel_block[2] > 0 ? fn->kernel_block[2] : 1);
      } else {
        fprintf(out, "(block = %d", fn->kernel_block[0]);
      }
      if (fn->kernel_threads_per_item > 1) {
        fprintf(out, ", per = warp");
      }
      fprintf(out, ")");
    }
    fprintf(out, " %s(", fn->name);
    for (size_t p = 0; p < fn->parameter_count; p++) {
      const char *name = fn->parameter_names ? fn->parameter_names[p] : NULL;
      const char *type = fn->parameter_types ? fn->parameter_types[p] : NULL;
      fprintf(out, "%s%s: %s", p ? ", " : "", name ? name : "arg",
              type ? type : "int64");
    }
    fprintf(out, ");\n");
    written++;
  }
  fclose(out);
  if (records) {
    printf("Generated kernel declarations: %s (%zu kernel%s, %zu record%s)\n",
           path, written, written == 1 ? "" : "s", records,
           records == 1 ? "" : "s");
  } else {
    printf("Generated kernel declarations: %s (%zu kernel%s)\n", path, written,
           written == 1 ? "" : "s");
  }
  return 1;
}

static void gpu_info_format_memory(long long bytes, char *out, size_t out_size) {
  if (bytes <= 0) {
    snprintf(out, out_size, "unknown");
    return;
  }
  long long tenths = (bytes * 10 + (1LL << 29)) / (1LL << 30);
  snprintf(out, out_size, "%lld.%lld GiB", tenths / 10, tenths % 10);
}

static void report_metal_info(const GpuMetalDetect *metal) {
  char memory[32];
  gpu_info_format_memory(metal->working_set, memory, sizeof(memory));
  printf("  Metal device      %s\n", metal->name[0] ? metal->name : "(unnamed)");
  printf("      Metal 3              %s\n",
         metal->metal3 ? "yes" : "no (Mettle kernels need Metal 3)");
  printf("      threadgroup memory   %d KiB\n", metal->threadgroup_memory / 1024);
  printf("      working set          %s%s\n", memory,
         metal->unified_memory ? " (unified with host)" : "");
  printf("  --emit-metal builds kernels for it; the runtime compiles them at\n"
         "  load time (Metal 3.2 by default).\n");
}

static int report_gpu_info(const char *default_target, int isa_major,
                           int isa_minor) {
  const GpuDetectResult *local = gpu_detect_local();
  const GpuMetalDetect *metal = gpu_detect_metal();
  printf("Mettle GPU target report\n");
  if (metal->available) {
    report_metal_info(metal);
    if (!local->available) {
      return metal->metal3 ? 0 : 1;
    }
  }

  if (!local->available) {
    printf("  Local devices     none (%s)\n", local->source);
    printf("  Default target    %s, PTX ISA %d.%d (cross-compile default)\n",
           default_target, isa_major, isa_minor);
    const char *ptxas_version = gpu_detect_ptxas_version();
    printf("  Assembler         %s%s\n", ptxas_version ? "ptxas " : "",
           ptxas_version ? ptxas_version : "ptxas not on PATH");
    printf("\n  --emit-ptx still works: PTX is text the driver compiles at\n"
           "  load time, so kernels can be built here and run elsewhere.\n");
    return 1;
  }

  if (local->driver_version > 0) {
    printf("  Driver            CUDA %d.%d (%s)\n", local->driver_version / 1000,
           (local->driver_version % 1000) / 10, local->source);
  } else {
    printf("  Driver            %s\n", local->source);
  }
  printf("  Devices           %d\n", local->device_count);
  for (int i = 0; i < local->device_count; i++) {
    const GpuDetectDevice *device = &local->devices[i];
    char target[32];
    char memory[32];
    if (!gpu_detect_ptx_target(i, target, sizeof(target))) {
      snprintf(target, sizeof(target), "unknown");
    }
    gpu_info_format_memory(device->total_memory, memory, sizeof(memory));
    printf("  [%d] %s\n", i, device->name[0] ? device->name : "(unnamed)");
    printf("      compute capability   %d.%d  ->  %s\n", device->compute_major,
           device->compute_minor, target);
    if (device->multiprocessor_count > 0) {
      printf("      multiprocessors      %d\n", device->multiprocessor_count);
    }
    if (device->warp_size > 0) {
      printf("      warp size            %d\n", device->warp_size);
    }
    if (device->max_threads_per_block > 0) {
      printf("      max threads / block  %d\n", device->max_threads_per_block);
    }
    if (device->max_shared_memory_per_block > 0) {
      printf("      shared mem / block   %d KiB\n",
             device->max_shared_memory_per_block / 1024);
    }
    printf("      global memory        %s%s\n", memory,
           device->integrated ? " (unified with host)" : "");
  }

  const char *ptxas_version = gpu_detect_ptxas_version();
  char selected[32];
  int have_selected = gpu_detect_ptx_target(0, selected, sizeof(selected));
  if (ptxas_version) {
    printf("  Assembler         ptxas %s", ptxas_version);
    if (have_selected) {
      printf(" (%s %s)", selected,
             gpu_detect_ptxas_supports(selected) ? "supported"
                                                 : "NOT supported");
    }
    printf("\n");
  } else {
    printf("  Assembler         ptxas not on PATH (only --report-occupancy "
           "needs it)\n");
  }
  printf("  Default target    %s, PTX ISA %d.%d\n",
         have_selected ? selected : default_target, isa_major, isa_minor);
  printf("\n  Build kernels for this machine with:\n"
         "    mettle --emit-ptx kernels.mettle -o kernels.ptx\n"
         "  Override the target with --gpu-arch=sm_NN, --gpu-arch=native, or\n"
         "  --gpu-arch=portable to build PTX that runs on older cards.\n");
  return 0;
}

typedef struct {
  int build_executable;
  int emit_object_explicit;
  int quiet_build;
  int linker_mode_explicit;
  int output_filename_explicit;
  int ptx_version_explicit;
  int gpu_arch_explicit;
  char detected_ptx_target[16];
} DriverFlags;

typedef enum {
  DRIVER_FLAG_UNMATCHED = 0,
  DRIVER_FLAG_TAKEN,
  DRIVER_FLAG_FAILED
} DriverFlagResult;

static DriverFlagResult parse_flag_shared_library(CompilerOptions *options,
                                                  int argc, char *argv[],
                                                  int *index) {
  int i = *index;
  (void)argc;

  if (strncmp(argv[i], "-l", 2) == 0 && argv[i][2] != '\0') {
    if (!add_string_option(&options->shared_libraries,
                           &options->shared_library_count, argv[i] + 2)) {
      fprintf(stderr, "Error: Failed to add library '%s'\n", argv[i] + 2);
      return DRIVER_FLAG_FAILED;
    }
  } else if (strcmp(argv[i], "--library") == 0 && i + 1 < argc) {
    if (!add_string_option(&options->shared_libraries,
                           &options->shared_library_count, argv[++i])) {
      fprintf(stderr, "Error: Failed to add library '%s'\n", argv[i]);
      return DRIVER_FLAG_FAILED;
    }
  } else if (strncmp(argv[i], "-L", 2) == 0 && argv[i][2] != '\0') {
    if (!add_string_option(&options->library_search_paths,
                           &options->library_search_path_count, argv[i] + 2)) {
      fprintf(stderr, "Error: Failed to add library path '%s'\n", argv[i] + 2);
      return DRIVER_FLAG_FAILED;
    }
  } else if ((strcmp(argv[i], "--library-path") == 0 ||
              strcmp(argv[i], "-L") == 0) &&
             i + 1 < argc) {
    if (!add_string_option(&options->library_search_paths,
                           &options->library_search_path_count, argv[++i])) {
      fprintf(stderr, "Error: Failed to add library path '%s'\n", argv[i]);
      return DRIVER_FLAG_FAILED;
    }
  } else if (strcmp(argv[i], "--rpath") == 0 && i + 1 < argc) {
    if (!add_string_option(&options->runpaths, &options->runpath_count,
                           argv[++i])) {
      fprintf(stderr, "Error: Failed to add rpath '%s'\n", argv[i]);
      return DRIVER_FLAG_FAILED;
    }
  } else if (strcmp(argv[i], "--shared") == 0) {
    options->shared_output = 1;
  } else if (strcmp(argv[i], "--pie") == 0) {
    options->pie = 1;
  } else if (strcmp(argv[i], "--export-dynamic") == 0 ||
             strcmp(argv[i], "-rdynamic") == 0) {
    options->export_dynamic = 1;
  } else if (strcmp(argv[i], "--soname") == 0 && i + 1 < argc) {
    options->soname = argv[++i];
  } else if (strcmp(argv[i], "--live") == 0) {
    options->live = 1;
  } else if (strcmp(argv[i], "--live-patch-all") == 0) {
    options->live_patch_all = 1;
  } else if (strcmp(argv[i], "--live-at-tick") == 0 && i + 1 < argc) {
    options->live_at_tick = strtoll(argv[++i], NULL, 10);
  } else if (strcmp(argv[i], "--live-patch") == 0 && i + 1 < argc) {
    options->live = 1;
    options->live_patch_target = argv[++i];
  } else if (strcmp(argv[i], "--dynamic-linker") == 0 && i + 1 < argc) {
    options->dynamic_linker = argv[++i];
  } else if (strcmp(argv[i], "--soname") == 0 ||
             strcmp(argv[i], "--live-patch") == 0 ||
             strcmp(argv[i], "--live-at-tick") == 0 ||
             strcmp(argv[i], "--dynamic-linker") == 0 ||
             strcmp(argv[i], "--rpath") == 0 ||
             strcmp(argv[i], "--library") == 0 ||
             strcmp(argv[i], "--library-path") == 0) {
    fprintf(stderr, "Error: Missing value after '%s'\n", argv[i]);
    return DRIVER_FLAG_FAILED;
  } else {
    return DRIVER_FLAG_UNMATCHED;
  }
  *index = i;
  return DRIVER_FLAG_TAKEN;
}

static DriverFlagResult parse_flag_output(CompilerOptions *options,
                                     DriverFlags *flags,
                                     int argc, char *argv[],
                                     int *index) {
  int i = *index;
  (void)argc;
  (void)flags;
  if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) {
    options->input_filename = argv[++i];
  } else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
    options->output_filename = argv[++i];
    flags->output_filename_explicit = 1;
  } else if (strcmp(argv[i], "-I") == 0) {
    if (i + 1 >= argc) {
      fprintf(stderr, "Error: Missing import directory after '-I'\n");
      return DRIVER_FLAG_FAILED;
    }
    if (!add_import_directory(options, argv[++i])) {
      fprintf(stderr, "Error: Failed to add import directory\n");
      return DRIVER_FLAG_FAILED;
    }
  } else if (strncmp(argv[i], "-I", 2) == 0 && argv[i][2] != '\0') {
    if (!add_import_directory(options, argv[i] + 2)) {
      fprintf(stderr, "Error: Failed to add import directory\n");
      return DRIVER_FLAG_FAILED;
    }
  } else if (strcmp(argv[i], "--stdlib") == 0 && i + 1 < argc) {
    options->stdlib_directory = argv[++i];
  } else if (strcmp(argv[i], "--build") == 0) {
    flags->build_executable = 1;
  } else if (strcmp(argv[i], "--quiet") == 0) {
    flags->quiet_build = 1;
  } else if (strcmp(argv[i], "--emit-asm") == 0) {
    fprintf(stderr,
            "Error: --emit-asm has been removed; Mettle only emits native "
            "objects now.\n");
    return DRIVER_FLAG_FAILED;
  } else if (strcmp(argv[i], "--emit-obj") == 0) {
    options->emit_object = 1;
    options->riscv_library = 1;
    flags->emit_object_explicit = 1;
  } else if ((strcmp(argv[i], "--emit-lib") == 0 ||
              strcmp(argv[i], "--emit-header") == 0) &&
             i + 1 < argc) {
    if (argv[i][7] == 'l') {
      options->riscv_archive_output = argv[i + 1];
    } else {
      options->riscv_header_output = argv[i + 1];
    }
    i++;
    options->emit_object = 1;
    options->riscv_library = 1;
  } else if (strcmp(argv[i], "--emit-lib") == 0 ||
             strcmp(argv[i], "--emit-header") == 0) {
    fprintf(stderr, "Error: Missing output path after '%s'\n", argv[i]);
    return DRIVER_FLAG_FAILED;
  } else if (strcmp(argv[i], "--linker") == 0 && i + 1 < argc) {
    flags->linker_mode_explicit = 1;
    if (!parse_linker_mode(argv[++i], &options->linker_mode)) {
      fprintf(stderr,
              "Error: Unknown linker mode '%s' (expected auto, internal, gcc, or msvc)\n",
              argv[i]);
      return DRIVER_FLAG_FAILED;
    }
  } else if (strcmp(argv[i], "--linker") == 0) {
    fprintf(stderr, "Error: Missing linker mode after '--linker'\n");
    return DRIVER_FLAG_FAILED;
  } else if (strcmp(argv[i], "--subsystem") == 0 && i + 1 < argc) {
    const char *name = argv[++i];
    if (strcmp(name, "windows") == 0 || strcmp(name, "gui") == 0) {
      options->windows_subsystem = 1;
    } else if (strcmp(name, "console") == 0) {
      options->windows_subsystem = 0;
    } else {
      fprintf(stderr,
              "Error: Unknown subsystem '%s' (expected console or windows)\n",
              name);
      return DRIVER_FLAG_FAILED;
    }
  } else if (strcmp(argv[i], "--subsystem") == 0) {
    fprintf(stderr, "Error: Missing subsystem after '--subsystem'\n");
    return DRIVER_FLAG_FAILED;
  } else if (strcmp(argv[i], "--link-arg") == 0 && i + 1 < argc) {
    if (!add_link_argument(options, argv[++i])) {
      fprintf(stderr, "Error: Failed to add linker argument\n");
      return DRIVER_FLAG_FAILED;
    }
  } else {
    DriverFlagResult shared =
        parse_flag_shared_library(options, argc, argv, &i);
    if (shared == DRIVER_FLAG_UNMATCHED) {
      return DRIVER_FLAG_UNMATCHED;
    }
    if (shared == DRIVER_FLAG_FAILED) {
      return DRIVER_FLAG_FAILED;
    }
  }
  *index = i;
  return DRIVER_FLAG_TAKEN;
}

static int is_bounds_flag(const char *arg) {
  return strcmp(arg, "--bounds-checks") == 0 ||
         strcmp(arg, "--no-bounds-checks") == 0;
}

static DriverFlagResult parse_flag_diagnostics(CompilerOptions *options,
                                     DriverFlags *flags,
                                     int argc, char *argv[],
                                     int *index) {
  int i = *index;
  (void)argc;
  (void)flags;
  if (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--debug") == 0) {
    options->debug_mode = 1;
    options->generate_debug_symbols = 1;
    options->generate_line_mapping = 1;
    options->generate_stack_trace_support = 1;
  } else if (strcmp(argv[i], "--dump-ast") == 0) {
    options->dump_ast = 1;
  } else if (strcmp(argv[i], "--dump-ir") == 0) {
    options->dump_ir = 1;
  } else if (strcmp(argv[i], "--ml-opt") == 0) {
    options->ml_opt = 1;
    options->optimize = 1;
  } else if (strcmp(argv[i], "--ml-opt-speculative") == 0) {
    options->ml_opt = 1;
    options->optimize = 1;
    putenv("METTLE_ML_SPECULATIVE=1");
  } else if (strncmp(argv[i], "--error-format=", 15) == 0) {
    const char *fmt = argv[i] + 15;
    error_reporter_set_format_json(strcmp(fmt, "json") == 0);
    error_reporter_set_format_short(strcmp(fmt, "short") == 0);
    if (strcmp(fmt, "json") != 0 && strcmp(fmt, "human") != 0 &&
        strcmp(fmt, "short") != 0) {
      fprintf(stderr,
              "Error: Unknown error format '%s' (expected human, short or "
              "json)\n",
              fmt);
      return DRIVER_FLAG_FAILED;
    }
  } else if (strncmp(argv[i], "--filter=", 9) == 0) {
    options->test_filter = argv[i] + 9;
  } else if (strncmp(argv[i], "--timeout=", 10) == 0) {
    char *end = NULL;
    double seconds = strtod(argv[i] + 10, &end);
    if (!end || *end != '\0' || seconds <= 0.0) {
      fprintf(stderr, "Error: '--timeout' takes a number of seconds, e.g. "
                      "--timeout=120\n");
      return DRIVER_FLAG_FAILED;
    }
    ir_comptime_set_test_timeout(seconds);
  } else if (strcmp(argv[i], "--pgo") == 0) {
    options->pgo = 1;
    options->optimize = 1;
  } else if (strcmp(argv[i], "--assume-no-signed-overflow") == 0) {
    options->assume_no_signed_overflow = 1;
  } else if (strcmp(argv[i], "--pgo-gen") == 0) {
    options->pgo_gen = 1;
    options->optimize = 1;
  } else if (strncmp(argv[i], "--pgo-use=", 10) == 0) {
    options->pgo_use = argv[i] + 10;
    options->optimize = 1;
  } else if (strcmp(argv[i], "--no-verify") == 0) {
    options->no_verify = 1;
  } else if (strcmp(argv[i], "--verify-stages") == 0) {
    options->verify_stages = 1;
    options->optimize = 1;
  } else if (is_bounds_flag(argv[i])) {
    options->no_bounds_checks = strcmp(argv[i], "--no-bounds-checks") == 0;
  } else if (strcmp(argv[i], "--verify") == 0) {
    const char *trusted = NULL;
    if (mettle_trust_mode_active(&trusted)) {
      fprintf(stderr,
              "error: --verify cannot run while %s is set: that mode records "
              "as established what it did not check, so validation would be "
              "checking a claim nothing made\n",
              trusted);
      return DRIVER_FLAG_FAILED;
    }
    ir_verify_set_enabled(1);
    options->optimize = 1;
  } else if (strcmp(argv[i], "--simd-report") == 0) {
    options->simd_report = 1;
  } else if (strcmp(argv[i], "--explain") == 0) {
    options->explain = 1;
  } else if (strncmp(argv[i], "--explain=", 10) == 0) {
    options->explain = 1;
    options->explain_filter = argv[i] + 10;
  } else if (strcmp(argv[i], "--explain-all") == 0) {
    options->explain = 1;
    options->explain_all = 1;
  } else if (strcmp(argv[i], "--explain-json") == 0) {
    options->explain = 1;
    options->explain_json = 1;
  } else if (strcmp(argv[i], "--annotate-asm") == 0) {
    options->annotate_asm = 1;
    options->optimize = 1;
    options->release = 1;
    options->explain = 1;
    options->asm_syntax = 2;
  } else if (strncmp(argv[i], "--annotate-lines=", 17) == 0) {
    const char *v = argv[i] + 17;
    int a = 0, b = 0;
    if (sscanf(v, "%d-%d", &a, &b) == 2) {
    } else if (sscanf(v, "%d", &a) == 1) {
      b = a;
    } else {
      fprintf(stderr, "Error: --annotate-lines expects A or A-B (got '%s')\n", v);
      return DRIVER_FLAG_FAILED;
    }
    if (a <= 0 || b < a) {
      fprintf(stderr, "Error: --annotate-lines range invalid: %s\n", v);
      return DRIVER_FLAG_FAILED;
    }
    options->annotate_q_lo = a;
    options->annotate_q_hi = b;
    options->annotate_asm = 1;
    options->optimize = 1;
    options->release = 1;
    options->explain = 1;
    if (!options->asm_syntax) options->asm_syntax = 0;
  } else if (strncmp(argv[i], "--annotate-fn=", 14) == 0) {
    options->annotate_q_fn = argv[i] + 14;
    options->annotate_asm = 1;
    options->optimize = 1;
    options->release = 1;
    options->explain = 1;
  } else if (strcmp(argv[i], "--annotate-hot") == 0 ||
             strncmp(argv[i], "--annotate-hot=", 15) == 0) {
    int n = 8;
    if (argv[i][14] == '=') n = atoi(argv[i] + 15);
    if (n <= 0) n = 8;
    options->annotate_hot = n;
    options->annotate_asm = 1;
    options->optimize = 1;
    options->release = 1;
    options->explain = 1;
  } else if (strncmp(argv[i], "--asm-syntax=", 13) == 0) {
    const char *v = argv[i] + 13;
    if (strcmp(v, "intel") == 0) {
      options->asm_syntax = 0;
    } else if (strcmp(v, "att") == 0) {
      options->asm_syntax = 1;
    } else if (strcmp(v, "both") == 0) {
      options->asm_syntax = 2;
    } else {
      fprintf(stderr,
              "Error: --asm-syntax must be intel, att, or both (got '%s')\n",
              v);
      return DRIVER_FLAG_FAILED;
    }
  } else {
    return DRIVER_FLAG_UNMATCHED;
  }
  *index = i;
  return DRIVER_FLAG_TAKEN;
}

static DriverFlagResult parse_flag_gpu(CompilerOptions *options,
                                     DriverFlags *flags,
                                     int argc, char *argv[],
                                     int *index) {
  int i = *index;
  (void)argc;
  (void)flags;
  if (strcmp(argv[i], "--emit-ptx") == 0) {
    options->emit_ptx = 1;
  } else if (strncmp(argv[i], "--emit-kernel-decls", 19) == 0) {
    options->emit_kernel_decls =
        argv[i][19] == '=' ? argv[i] + 20 : "";
    if (argv[i][19] != '\0' && argv[i][19] != '=') {
      fprintf(stderr, "Error: unknown option '%s'\n", argv[i]);
      return DRIVER_FLAG_FAILED;
    }
  } else if (strncmp(argv[i], "--gpu-arch=", 11) == 0) {
    const char *arch = argv[i] + 11;
    flags->gpu_arch_explicit = 1;
    if (strcmp(arch, "gb10") == 0) {
      options->ptx_target = "sm_121a";
      if (!flags->ptx_version_explicit) {
        options->ptx_isa_major = 8;
        options->ptx_isa_minor = 8;
      }
    } else if (strcmp(arch, "native") == 0) {
      if (!gpu_detect_ptx_target(0, flags->detected_ptx_target,
                                 sizeof(flags->detected_ptx_target))) {
        fprintf(stderr,
                "Error: --gpu-arch=native found no local NVIDIA device (%s); "
                "name a target with --gpu-arch=sm_NN to cross-compile\n",
                gpu_detect_local()->source);
        return DRIVER_FLAG_FAILED;
      }
      options->ptx_target = flags->detected_ptx_target;
    } else if (strcmp(arch, "portable") == 0) {
      options->ptx_target = "compute_75";
      if (!flags->ptx_version_explicit) {
        options->ptx_isa_major = 6;
        options->ptx_isa_minor = 4;
      }
    } else if (strncmp(arch, "sm_", 3) == 0 ||
               strncmp(arch, "compute_", 8) == 0) {
      options->ptx_target = arch;
    } else {
      fprintf(stderr,
              "Error: --gpu-arch expects gb10, portable, sm_NN, or "
              "compute_NN (got '%s')\n",
              arch);
      return DRIVER_FLAG_FAILED;
    }
  } else if (strncmp(argv[i], "--ptx-version=", 14) == 0) {
    const char *version = argv[i] + 14;
    int major = 0, minor = 0;
    char trailing = '\0';
    if (sscanf(version, "%d.%d%c", &major, &minor, &trailing) != 2 ||
        major < 1 || major > 99 || minor < 0 || minor > 9) {
      fprintf(stderr,
              "Error: --ptx-version expects MAJOR.MINOR (got '%s')\n",
              version);
      return DRIVER_FLAG_FAILED;
    }
    options->ptx_isa_major = major;
    options->ptx_isa_minor = minor;
    flags->ptx_version_explicit = 1;
  } else if (strncmp(argv[i], "--gpu-tensor-tuple-budget=", 26) == 0) {
    const char *value = argv[i] + 26;
    int budget = 0;
    char trailing = '\0';
    if (sscanf(value, "%d%c", &budget, &trailing) != 1 || budget < 0 ||
        budget > 4096) {
      fprintf(stderr,
              "Error: --gpu-tensor-tuple-budget expects 0..4096 (got '%s')\n",
              value);
      return DRIVER_FLAG_FAILED;
    }
    options->ptx_tensor_tuple_budget = budget;
  } else if (strcmp(argv[i], "--report-occupancy") == 0) {
    options->report_occupancy = 1;
  } else if (strcmp(argv[i], "--gpu-checks") == 0) {
    options->gpu_checks = 1;
  } else if (strcmp(argv[i], "--no-gpu-line-tables") == 0) {
    options->gpu_no_line_tables = 1;
  } else if (strcmp(argv[i], "--gpu-tier") == 0) {
    options->gpu_tier = 1;
  } else if (strncmp(argv[i], "--gpu-tiers=", 12) == 0) {
    options->gpu_tiers = argv[i] + 12;
    options->gpu_tier = 1;
  } else if (strcmp(argv[i], "--device-image") == 0) {
    options->device_image = 1;
  } else if (strncmp(argv[i], "--explain-fragment=", 19) == 0) {
    options->explain_fragment = argv[i] + 19;
    options->explain = 1;
    options->explain_json = 1;
  } else if (strcmp(argv[i], "--device-report-only") == 0) {
    options->device_report_only = 1;
  } else if (strcmp(argv[i], "--report-launches") == 0) {
    options->report_launches = 1;
  } else if (strcmp(argv[i], "--allow-faults") == 0) {
    options->allow_faults = 1;
  } else if (strcmp(argv[i], "--report-gpu-types") == 0) {
    options->report_gpu_types = 1;
  } else {
    return DRIVER_FLAG_UNMATCHED;
  }
  *index = i;
  return DRIVER_FLAG_TAKEN;
}

static DriverFlagResult parse_flag_cycles(CompilerOptions *options,
                                          DriverFlags *flags, int argc,
                                          char *argv[], int *index) {
  const char *argument = argv[*index];
  (void)argc;
  (void)flags;
  if (strcmp(argument, "--measure-cycles") == 0) {
    options->measure_cycles = 1;
    return DRIVER_FLAG_TAKEN;
  }
  if (strncmp(argument, "--block-cycles=", 15) == 0) {
    options->block_cycles_path = argument + 15;
    return DRIVER_FLAG_TAKEN;
  }
  return DRIVER_FLAG_UNMATCHED;
}

static DriverFlagResult parse_flag_checks(CompilerOptions *options,
                                     DriverFlags *flags,
                                     int argc, char *argv[],
                                     int *index) {
  int i = *index;
  (void)argc;
  (void)flags;
  if (strcmp(argv[i], "--old") == 0 && i + 1 < argc) {
    options->swap_old_name = argv[++i];
  } else if (strcmp(argv[i], "--new") == 0 && i + 1 < argc) {
    options->swap_new_name = argv[++i];
  } else if (strcmp(argv[i], "--report-rules") == 0) {
    options->report_rules = 1;
  } else if (strcmp(argv[i], "--check-proofs") == 0) {
    options->check_proofs = 1;
  } else if (strcmp(argv[i], "--record-trace") == 0) {
    options->record_trace = 1;
  } else if (strcmp(argv[i], "--check-overflow") == 0) {
    options->check_overflow = 1;
  } else if (strcmp(argv[i], "--check-deadlines") == 0) {
    options->check_deadlines = 1;
  } else if (strcmp(argv[i], "--report-deadlines") == 0) {
    options->report_deadlines = 1;
  } else if (strcmp(argv[i], "--check-tasks") == 0) {
    options->check_tasks = 1;
  } else if (strcmp(argv[i], "--check-effects") == 0) {
    options->check_effects = 1;
  } else if (strcmp(argv[i], "--check-purity-fault") == 0) {
    options->check_purity_fault = 1;
  } else if (strcmp(argv[i], "--report-proofs") == 0) {
    options->report_proofs = 1;
  } else if (strcmp(argv[i], "--report-twins") == 0) {
    options->report_twins = 1;
  } else if (strcmp(argv[i], "--fix") == 0) {
    options->apply_rule_fixes = 1;
  } else if (strcmp(argv[i], "--report-effects") == 0) {
    options->report_effects = 1;
  } else if (strncmp(argv[i], "--proof-budget=", 15) == 0) {
    long long budget = strtoll(argv[i] + 15, NULL, 10);
    if (budget <= 0) {
      fprintf(stderr, "--proof-budget must be a positive step count\n");
      return DRIVER_FLAG_FAILED;
    }
    options->proof_budget = budget;
    options->proof_budget_set = 1;
  } else if (strncmp(argv[i], "--effect-budget=", 16) == 0) {
    long long budget = strtoll(argv[i] + 16, NULL, 10);
    if (budget <= 0) {
      fprintf(stderr, "--effect-budget must be a positive step count\n");
      return DRIVER_FLAG_FAILED;
    }
    options->effect_budget = budget;
    options->effect_budget_set = 1;
  } else if (strncmp(argv[i], "--rule-budget=", 14) == 0) {
    long long budget = strtoll(argv[i] + 14, NULL, 10);
    if (budget <= 0) {
      fprintf(stderr, "--rule-budget must be a positive step count\n");
      return DRIVER_FLAG_FAILED;
    }
    options->rule_budget = budget;
    options->rule_budget_set = 1;
  } else if (strcmp(argv[i], "--report-meta") == 0) {
    options->report_meta = 1;
    mettle_function_jobs_allow_threads(0);
  } else if (strncmp(argv[i], "--meta-budget=", 14) == 0) {
    long long budget = atoll(argv[i] + 14);
    if (budget <= 0) {
      fprintf(stderr, "--meta-budget must be a positive step count\n");
      return DRIVER_FLAG_FAILED;
    }
    options->meta_budget = budget;
    options->meta_budget_set = 1;
  } else if (strcmp(argv[i], "--report-expansion") == 0) {
    options->report_expansion = 1;
  } else if (strncmp(argv[i], "--expansion-budget=", 19) == 0) {
    long long budget = atoll(argv[i] + 19);
    if (budget < 0) {
      fprintf(stderr, "--expansion-budget must not be negative\n");
      return DRIVER_FLAG_FAILED;
    }
    options->expansion_budget = (size_t)budget;
    options->expansion_budget_set = 1;
  } else if (strncmp(argv[i], "--sms=", 6) == 0) {
    int sms = atoi(argv[i] + 6);
    if (sms < 1 || sms > 1024) {
      fprintf(stderr, "Error: --sms expects an SM count from 1 to 1024 "
                      "(got '%s')\n",
              argv[i] + 6);
      return DRIVER_FLAG_FAILED;
    }
    options->report_sms = sms;
  } else if (strcmp(argv[i], "--emit-spirv") == 0) {
    options->emit_spirv = 1;
  } else if (strcmp(argv[i], "--emit-metal") == 0) {
    options->emit_metal = 1;
  } else if (strncmp(argv[i], "--metal-version=", 16) == 0) {
    MslEmitOptions metal_options;
    msl_emit_default_options(&metal_options);
    if (!msl_parse_version(argv[i] + 16, &metal_options)) {
      fprintf(stderr,
              "Error: --metal-version expects 3.1, 3.2, 4.0 or 4.1 (got "
              "'%s')\n",
              argv[i] + 16);
      return DRIVER_FLAG_FAILED;
    }
    options->metal_version_major = metal_options.version_major;
    options->metal_version_minor = metal_options.version_minor;
  } else if (strcmp(argv[i], "--metal-fast-math") == 0) {
    options->metal_fast_math = 1;
  } else if (strncmp(argv[i], "--gpu-provider=", 15) == 0) {
    if (strcmp(argv[i] + 15, "cuda") == 0) {
      options->gpu_provider = 1;
    } else if (strcmp(argv[i] + 15, "metal") == 0) {
      options->gpu_provider = 2;
    } else {
      fprintf(stderr,
              "Error: --gpu-provider expects cuda or metal (got '%s')\n",
              argv[i] + 15);
      return DRIVER_FLAG_FAILED;
    }
  } else {
    return DRIVER_FLAG_UNMATCHED;
  }
  *index = i;
  return DRIVER_FLAG_TAKEN;
}

static DriverFlagResult parse_flag_codegen(CompilerOptions *options,
                                     DriverFlags *flags,
                                     int argc, char *argv[],
                                     int *index) {
  int i = *index;
  (void)argc;
  (void)flags;
  if (strcmp(argv[i], "--emit-arm64") == 0) {
    options->emit_arm64 = 1;
  } else if (strcmp(argv[i], "--emit-arm64-obj") == 0) {
    options->emit_arm64_obj = 1;
  } else if (strcmp(argv[i], "-g") == 0 ||
             strcmp(argv[i], "--debug-symbols") == 0) {
    options->generate_debug_symbols = 1;
  } else if (strcmp(argv[i], "-l") == 0 ||
             strcmp(argv[i], "--line-mapping") == 0) {
    options->generate_line_mapping = 1;
  } else if (strcmp(argv[i], "-s") == 0 ||
             strcmp(argv[i], "--stack-trace") == 0) {
    options->generate_stack_trace_support = 1;
  } else if (strcmp(argv[i], "--no-crash-report") == 0) {
    options->generate_crash_report = 0;
  } else if (strncmp(argv[i], "--crash-report=", 15) == 0) {
    options->crash_report_level = argv[i] + 15;
  } else if (strcmp(argv[i], "--debug-format") == 0 && i + 1 < argc) {
    options->debug_format = argv[++i];
  } else if (strcmp(argv[i], "-O0") == 0) {
    options->optimize = options->release;
  } else if (strcmp(argv[i], "-O") == 0 || strcmp(argv[i], "-O1") == 0 ||
             strcmp(argv[i], "-O2") == 0 || strcmp(argv[i], "-O3") == 0 ||
             strcmp(argv[i], "-Os") == 0 ||
             strcmp(argv[i], "--optimize") == 0) {
    options->optimize = 1;
  } else if (strcmp(argv[i], "-r") == 0 ||
             strcmp(argv[i], "--release") == 0) {
    options->release = 1;
    options->optimize = 1;
  } else if (strcmp(argv[i], "--strip-comments") == 0) {
    fprintf(stderr,
            "Error: --strip-comments has been removed; Mettle no longer "
            "emits text assembly.\n");
    return DRIVER_FLAG_FAILED;
  } else if (strcmp(argv[i], "--prelude") == 0) {
    options->prelude = 1;
  } else if (strcmp(argv[i], "--profile") == 0) {
    options->profile = 1;
  } else if (strcmp(argv[i], "--profile-runtime") == 0) {
    options->profile_runtime = 1;
  } else if (strcmp(argv[i], "--profile-runtime-ops") == 0) {
    options->profile_runtime_ops = 1;
  } else if (strcmp(argv[i], "--profile-blocks") == 0) {
    options->profile_blocks = 1;
    options->profile_runtime = 1;
  } else if (strcmp(argv[i], "--debug-hooks") == 0) {
    options->debug_hooks = 1;
  } else if (strcmp(argv[i], "--safe") == 0) {
    options->safe = 1;
  } else if (strcmp(argv[i], "--native-heap") == 0) {
    options->native_heap = 1;
  } else if (strcmp(argv[i], "--leaks") == 0) {
    options->leaks = 1;
  } else if (strcmp(argv[i], "--explore") == 0) {
    options->explore = 1;
  } else if (strcmp(argv[i], "--static") == 0) {
    options->static_link = 1;
  } else if (strcmp(argv[i], "--musl") == 0) {
    options->musl_link = 1;
    options->static_link = 1;
  } else if (strcmp(argv[i], "--tracy") == 0) {
    options->tracy = 1;
  } else if (strcmp(argv[i], "--tracy-dir") == 0 && i + 1 < argc) {
    options->tracy_directory = argv[++i];
  } else if (strcmp(argv[i], "--tracy-dir") == 0) {
    fprintf(stderr, "Error: Missing path after '--tracy-dir'\n");
    return DRIVER_FLAG_FAILED;
  } else {
    return DRIVER_FLAG_UNMATCHED;
  }
  *index = i;
  return DRIVER_FLAG_TAKEN;
}

static DriverFlagResult parse_flag_target(CompilerOptions *options,
                                     DriverFlags *flags,
                                     int argc, char *argv[],
                                     int *index) {
  int i = *index;
  (void)argc;
  (void)flags;
  if (strcmp(argv[i], "--target") == 0 && i + 1 < argc) {
    char target_error[256];
    options->target_triple = argv[++i];
    if (target_argument_is_description(options->target_triple)) {
      options->target_desc_path = options->target_triple;
      *index = i;
      return DRIVER_FLAG_TAKEN;
    }
    if (!mtlc_target_select(options->target_triple, target_error,
                            sizeof(target_error))) {
      fprintf(stderr, "Error: %s\n", target_error);
      return DRIVER_FLAG_FAILED;
    }
    if (mtlc_target()->arch == MTLC_TARGET_ARCH_AARCH64) {
      options->emit_arm64_obj = 1;
    }
  } else if (strcmp(argv[i], "--report-target") == 0) {
    options->report_target = 1;
  } else if (strcmp(argv[i], "--target") == 0) {
    fprintf(stderr, "Error: Missing triple after '--target'; known targets "
                    "are %s\n",
            mtlc_target_triple_list());
    return DRIVER_FLAG_FAILED;
  } else if (strncmp(argv[i], "--target=", 9) == 0) {
    char target_error[256];
    options->target_triple = argv[i] + 9;
    if (target_argument_is_description(options->target_triple)) {
      options->target_desc_path = options->target_triple;
      *index = i;
      return DRIVER_FLAG_TAKEN;
    }
    if (!mtlc_target_select(options->target_triple, target_error,
                            sizeof(target_error))) {
      fprintf(stderr, "Error: %s\n", target_error);
      return DRIVER_FLAG_FAILED;
    }
    if (mtlc_target()->arch == MTLC_TARGET_ARCH_AARCH64) {
      options->emit_arm64_obj = 1;
    }
  } else if (strcmp(argv[i], "--image-base") == 0 && i + 1 < argc) {
    char *end = NULL;
    unsigned long long base = strtoull(argv[++i], &end, 0);
    if (!end || *end != '\0') {
      fprintf(stderr, "Error: '--image-base' takes an address, e.g. 0x7c00\n");
      return DRIVER_FLAG_FAILED;
    }
    options->image_base = base;
    options->image_base_set = 1;
    mtlc_target_set_image_base(base);
  } else if (strcmp(argv[i], "--image-base") == 0) {
    fprintf(stderr, "Error: Missing address after '--image-base'\n");
    return DRIVER_FLAG_FAILED;
  } else if (strcmp(argv[i], "--emit-flat") == 0 && i + 1 < argc) {
    options->flat_output = argv[++i];
    options->emit_object = 1;
  } else if (strcmp(argv[i], "--emit-flat") == 0) {
    fprintf(stderr, "Error: Missing output path after '--emit-flat'\n");
    return DRIVER_FLAG_FAILED;
  } else if (strcmp(argv[i], "--emit-efi") == 0 && i + 1 < argc) {
    options->flat_output = argv[++i];
    options->image_container = METTLE_IMAGE_EFI;
    options->emit_object = 1;
  } else if (strcmp(argv[i], "--emit-efi") == 0) {
    fprintf(stderr, "Error: Missing output path after '--emit-efi'\n");
    return DRIVER_FLAG_FAILED;
  } else if (strcmp(argv[i], "--emit-elf") == 0 && i + 1 < argc) {
    options->elf_output = argv[++i];
  } else if (strcmp(argv[i], "--emit-elf") == 0) {
    fprintf(stderr, "Error: Missing output path after '--emit-elf'\n");
    return DRIVER_FLAG_FAILED;
  } else if (strcmp(argv[i], "--emit-profile-map") == 0 && i + 1 < argc) {
    options->riscv_emit_profile_map = argv[++i];
  } else if (strcmp(argv[i], "--profile-use") == 0 && i + 1 < argc) {
    options->riscv_profile = argv[++i];
  } else if (strcmp(argv[i], "--profile-map") == 0 && i + 1 < argc) {
    options->riscv_profile_map = argv[++i];
  } else if (strcmp(argv[i], "--riscv-rival") == 0 && i + 1 < argc) {
    ++i;
    options->riscv_rival = strcmp(argv[i], "plain") == 0       ? 2
                           : strcmp(argv[i], "unthreaded") == 0 ? 3
                                                                : 1;
    compile_mute_output();
  } else if (strcmp(argv[i], "--debug-compiler") == 0) {
    options->debug_compiler = 1;
  } else {
    return DRIVER_FLAG_UNMATCHED;
  }
  *index = i;
  return DRIVER_FLAG_TAKEN;
}

static DriverFlagResult parse_flag_explain_view(CompilerOptions *options,
                                                DriverFlags *flags, int argc,
                                                char *argv[], int *index) {
  int taken;
  (void)flags;
  (void)argc;
  if (!options->explain_view) {
    return DRIVER_FLAG_UNMATCHED;
  }
  taken = mettle_explain_parse_flag(options, argv[*index]);
  return taken < 0 ? DRIVER_FLAG_FAILED
         : taken   ? DRIVER_FLAG_TAKEN
                   : DRIVER_FLAG_UNMATCHED;
}

static DriverFlagResult parse_flag_ownership(CompilerOptions *options,
                                             DriverFlags *flags, int argc,
                                             char *argv[], int *index) {
  const char *arg = argv[*index];
  (void)flags;
  (void)argc;
  if (strcmp(arg, "--fix-print") == 0) {
    options->print_fixes = 1;
  } else if (strcmp(arg, "--ownership-json") == 0) {
    options->ownership_json = 1;
  } else if (strcmp(arg, "--focus") == 0) {
    options->expand_focus = 1;
  } else {
    return DRIVER_FLAG_UNMATCHED;
  }
  return DRIVER_FLAG_TAKEN;
}

static int board_name_is_file(const char *name) {
  size_t length = name ? strlen(name) : 0;
  return length > 7 && length < 900 &&
         strcmp(name + length - 7, ".mettle") == 0;
}

static int board_name_is_valid(const char *name) {
  size_t length = strlen(name);
  size_t i;
  if (board_name_is_file(name)) {
    return 1;
  }
  if (length == 0 || length > 48) {
    return 0;
  }
  for (i = 0; i < length; i++) {
    char c = name[i];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
          c == '_')) {
      return 0;
    }
  }
  return 1;
}

static DriverFlagResult parse_flag_board(CompilerOptions *options,
                                         DriverFlags *flags, int argc,
                                         char *argv[], int *index) {
  int i = *index;
  (void)flags;
  if (strcmp(argv[i], "--board") != 0) {
    return DRIVER_FLAG_UNMATCHED;
  }
  if (i + 1 >= argc) {
    fprintf(stderr, "Error: Missing board name after '--board', e.g. "
                    "--board qemu-virt\n");
    return DRIVER_FLAG_FAILED;
  }
  if (!board_name_is_valid(argv[i + 1])) {
    fprintf(stderr, "Error: '%s' is not a board name; a board is named in "
                    "lower case letters, digits and dashes, e.g. qemu-virt\n",
            argv[i + 1]);
    return DRIVER_FLAG_FAILED;
  }
  options->board = argv[i + 1];
  *index = i + 1;
  return DRIVER_FLAG_TAKEN;
}

static DriverFlagResult parse_flag_isa(CompilerOptions *options,
                                       DriverFlags *flags, int argc,
                                       char *argv[], int *index) {
  int i = *index;
  (void)flags;
  if (strcmp(argv[i], "--isa") != 0) {
    return DRIVER_FLAG_UNMATCHED;
  }
  if (i + 1 >= argc || argv[i + 1][0] == '-') {
    fprintf(stderr, "Error: Missing ISA string after '--isa', e.g. "
                    "--isa rv32imac_zba_zbb\n");
    return DRIVER_FLAG_FAILED;
  }
  options->isa = argv[i + 1];
  *index = i + 1;
  return DRIVER_FLAG_TAKEN;
}

static DriverFlagResult parse_flag_abi(CompilerOptions *options,
                                       DriverFlags *flags, int argc,
                                       char *argv[], int *index) {
  int i = *index;
  (void)flags;
  if (strcmp(argv[i], "--abi") != 0) {
    return DRIVER_FLAG_UNMATCHED;
  }
  if (i + 1 >= argc || argv[i + 1][0] == '-') {
    fprintf(stderr, "Error: Missing calling convention after '--abi': "
                    "ilp32, ilp32f, ilp32d, lp64, lp64f or lp64d\n");
    return DRIVER_FLAG_FAILED;
  }
  options->abi = argv[i + 1];
  *index = i + 1;
  return DRIVER_FLAG_TAKEN;
}

static DriverFlagResult parse_flag_objective(CompilerOptions *options,
                                             DriverFlags *flags, int argc,
                                             char *argv[], int *index) {
  int i = *index;
  (void)flags;
  if (strcmp(argv[i], "--objective") != 0) {
    return DRIVER_FLAG_UNMATCHED;
  }
  if (i + 1 >= argc || rm_objective_from_name(argv[i + 1]) < 0) {
    fprintf(stderr, "Error: '--objective' takes balanced, size or speed\n");
    return DRIVER_FLAG_FAILED;
  }
  options->objective = argv[i + 1];
  *index = i + 1;
  return DRIVER_FLAG_TAKEN;
}

static DriverFlagResult parse_flag_stack(CompilerOptions *options,
                                         DriverFlags *flags, int argc,
                                         char *argv[], int *index) {
  int i = *index;
  (void)flags;
  if (strcmp(argv[i], "--stack-check") == 0) {
    options->stack_check = 1;
    return DRIVER_FLAG_TAKEN;
  }
  if (strcmp(argv[i], "--stack-map") != 0) {
    return DRIVER_FLAG_UNMATCHED;
  }
  if (i + 1 >= argc) {
    fprintf(stderr, "Error: Missing file name after '--stack-map'\n");
    return DRIVER_FLAG_FAILED;
  }
  options->stack_map = argv[i + 1];
  *index = i + 1;
  return DRIVER_FLAG_TAKEN;
}

static DriverFlagResult parse_flag_core(CompilerOptions *options,
                                        DriverFlags *flags, int argc,
                                        char *argv[], int *index) {
  int i = *index;
  (void)flags;
  if (strcmp(argv[i], "--core") != 0) {
    return DRIVER_FLAG_UNMATCHED;
  }
  if (i + 1 >= argc || rm_core_from_name(argv[i + 1]) < 0) {
    fprintf(stderr, "Error: '--core' takes generic or hazard3\n");
    return DRIVER_FLAG_FAILED;
  }
  options->core = argv[i + 1];
  *index = i + 1;
  return DRIVER_FLAG_TAKEN;
}

typedef DriverFlagResult (*DriverFlagParser)(CompilerOptions *, DriverFlags *,
                                             int, char **, int *);

static const DriverFlagParser DRIVER_FLAG_PARSERS[] = {
    parse_flag_explain_view, parse_flag_output, parse_flag_diagnostics,
    parse_flag_gpu, parse_flag_checks, parse_flag_cycles,
    parse_flag_ownership,
    parse_flag_codegen, parse_flag_target, parse_flag_board, parse_flag_isa,
    parse_flag_abi, parse_flag_objective, parse_flag_stack,
    parse_flag_core};

static int subcommand_flag_takes_value(const char *argument) {
  static const char *const with_value[] = {
      "-I",        "-L",       "-l",         "-o",
      "--stdlib",  "--rpath",  "--link-arg", "--target",
      "--library", "--soname", "--dynamic-linker", "--library-path",
      "--board",   "--isa",    "--objective", "--abi", "--stack-map",
      "--core"};
  for (size_t i = 0; i < sizeof(with_value) / sizeof(with_value[0]); i++) {
    if (strcmp(argument, with_value[i]) == 0) {
      return 1;
    }
  }
  return 0;
}

static int subcommand_argument_is_flag(const char *argument) {
  return argument[0] == '-' && argument[1] != '\0' &&
         !(argument[1] >= '0' && argument[1] <= '9') && argument[1] != '.';
}

static int split_subcommand_flags(int argc, char *argv[], int first,
                                  const char **positional,
                                  int *positional_count) {
  char **flags = malloc((size_t)argc * sizeof(char *));
  int flag_count = 0;
  *positional_count = 0;
  if (!flags) {
    return argc;
  }
  for (int i = first; i < argc; i++) {
    if (subcommand_argument_is_flag(argv[i])) {
      flags[flag_count++] = argv[i];
      if (subcommand_flag_takes_value(argv[i]) && i + 1 < argc) {
        flags[flag_count++] = argv[++i];
      }
    } else if (positional) {
      positional[(*positional_count)++] = argv[i];
    }
  }
  for (int i = 0; i < flag_count; i++) {
    argv[2 + i] = flags[i];
  }
  free(flags);
  return 2 + flag_count;
}

static int parse_arguments(CompilerOptions *options, DriverFlags *flags,
                           int argc, char *argv[]) {
  for (int i = 1; i < argc; i++) {
    DriverFlagResult taken = DRIVER_FLAG_UNMATCHED;
    size_t group;
    for (group = 0;
         group < sizeof(DRIVER_FLAG_PARSERS) / sizeof(DRIVER_FLAG_PARSERS[0]);
         group++) {
      taken = DRIVER_FLAG_PARSERS[group](options, flags, argc, argv, &i);
      if (taken != DRIVER_FLAG_UNMATCHED) {
        break;
      }
    }
    if (taken == DRIVER_FLAG_FAILED) {
      return 1;
    }
    if (taken == DRIVER_FLAG_TAKEN) {
      continue;
    }
    if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
      print_usage(argv[0]);
      return 0;
    }
    if (argv[i][0] == '-' && argv[i][1] != '\0') {
      fprintf(stderr,
              "Error: unknown option '%s'; run `mettle --help` for the "
              "options\n",
              argv[i]);
      return 1;
    }
    if (!options->input_filename) {
      if (!strpbrk(argv[i], "./\\:")) {
        FILE *probe = fopen(argv[i], "rb");
        if (!probe) {
          fprintf(stderr,
                  "Error: unknown command '%s'; run `mettle --help` for the "
                  "commands\n",
                  argv[i]);
          return 1;
        }
        fclose(probe);
      }
      options->input_filename = argv[i];
      continue;
    }
    fprintf(stderr, "Error: Unknown or misplaced argument '%s'\n", argv[i]);
    print_usage(argv[0]);
    return 1;
  }
  return -1;
}

int mettle_input_argument_index(int argc, char **argv, int first) {
  CompilerOptions options = {0};
  DriverFlags flags = {0};
  for (int i = first; i < argc; i++) {
    DriverFlagResult taken = DRIVER_FLAG_UNMATCHED;
    if (strcmp(argv[i], "--") == 0) {
      return i + 1 < argc ? i + 1 : METTLE_INPUT_MISSING;
    }
    if (argv[i][0] != '-') {
      return i;
    }
    if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
      return METTLE_INPUT_HELP;
    }
    for (size_t group = 0;
         group < sizeof(DRIVER_FLAG_PARSERS) / sizeof(DRIVER_FLAG_PARSERS[0]) &&
         taken == DRIVER_FLAG_UNMATCHED;
         group++) {
      taken = DRIVER_FLAG_PARSERS[group](&options, &flags, argc, argv, &i);
    }
    if (taken == DRIVER_FLAG_FAILED) {
      return METTLE_INPUT_BAD_FLAG;
    }
    if (taken == DRIVER_FLAG_UNMATCHED) {
      fprintf(stderr, "Error: Unknown argument '%s'\n", argv[i]);
      return METTLE_INPUT_BAD_FLAG;
    }
  }
  return METTLE_INPUT_MISSING;
}

static void mettle_note_runtime_objects(const CompilerOptions *options,
                                        const char *directory) {
  if (!directory || !options->debug_mode || options->dump_ir ||
      (mtlc_target()->freestanding && compile_targets_riscv())) {
    return;
  }
  fprintf(stderr,
          "Note: transitional runtime objects detected at '%s'. Use --build "
          "to assemble and link them automatically when needed (most "
          "programs link nothing from this directory).\n",
          directory);
}

static void mettle_note_riscv_debug(const CompilerOptions *options,
                                    int building) {
  const char *flag = options->debug_mode               ? "-d"
                     : options->generate_debug_symbols ? "-g"
                     : options->generate_line_mapping  ? "-l"
                     : options->generate_stack_trace_support ? "-s"
                                                             : NULL;
  int riscv = mtlc_target()->arch == MTLC_TARGET_ARCH_RISCV64 ||
              mtlc_target()->arch == MTLC_TARGET_ARCH_RISCV32;
  int bare = mtlc_target()->os == MTLC_TARGET_OS_NONE;
  if (!flag || !riscv || options->riscv_rival) {
    return;
  }
  if (flag[1] == 's') {
    return;
  }
  if (bare && !options->elf_output) {
    fprintf(stderr,
            "Note: %s on %s writes line and frame information into the ELF "
            "file --emit-elf <file> writes; the flat image is the one a build "
            "without %s gives\n",
            flag, mtlc_target()->triple, flag);
  } else if (!bare && !building) {
    fprintf(stderr,
            "Note: %s on %s writes line and frame information into the "
            "executable --build links; an object written alone carries its "
            "symbol table and nothing more\n",
            flag, mtlc_target()->triple);
  }
}

static int mettle_check_effects_refused(const CompilerOptions *options) {
  if (!options->check_effects) {
    return 0;
  }
  if (mtlc_target_is_riscv_linux(mtlc_target())) {
    fprintf(stderr,
            "Error: --check-effects is not supported on the %s target: "
            "Mettle's own RISC-V runtime keeps no effect stack\n",
            mtlc_target()->triple);
    return 1;
  }
  if (mtlc_target()->freestanding) {
    fprintf(stderr,
            "Error: --check-effects on the %s target has no runtime to keep "
            "the effect stack in, and a freestanding image links no "
            "library\n",
            mtlc_target()->triple);
    return 1;
  }
  return 0;
}

static void mettle_freestanding_stack_trace(CompilerOptions *options) {
  if (!options->generate_stack_trace_support || !mtlc_target()->freestanding) {
    return;
  }
  if (options->generate_crash_report &&
      (mtlc_target()->arch == MTLC_TARGET_ARCH_RISCV64 ||
       mtlc_target()->arch == MTLC_TARGET_ARCH_RISCV32)) {
    options->generate_crash_report = 2;
  }
  options->generate_stack_trace_support = 0;
}

static void mettle_safe_note_untracked(const CompilerOptions *options) {
  if (options->riscv_rival || options->explain_view) {
    return;
  }
  fprintf(stderr,
          "Note: --safe on the %s target tracks heap blocks and checks null "
          "pointers and array bounds; it does not track stack or global "
          "arrays reached through a pointer\n",
          mtlc_target()->triple);
}

static int mettle_safe_refused(const CompilerOptions *options, int building) {
  if (options->safe && mtlc_target_is_riscv_linux(mtlc_target())) {
    if (building) {
      mettle_safe_note_untracked(options);
    } else if (!options->explain_view) {
      fprintf(stderr,
              "Note: --safe on the %s target tracks allocations in a program "
              "built with --build, which links the map; this object checks "
              "null pointers and array bounds\n",
              mtlc_target()->triple);
    }
    return 0;
  }
  if (!options->safe || !mtlc_target()->freestanding ||
      mtlc_target_is_riscv_linux(mtlc_target())) {
    return 0;
  }
  if (mtlc_target()->arch == MTLC_TARGET_ARCH_RISCV64 ||
      mtlc_target()->arch == MTLC_TARGET_ARCH_RISCV32) {
    if (options->board && !(options->riscv_library && !options->flat_output)) {
      mettle_safe_note_untracked(options);
      return 0;
    }
    fprintf(stderr,
            "Note: --safe on the %s target checks null pointers and array "
            "bounds; allocation tracking (use after free, double free, "
            "bounds through a pointer) keeps its map in a board's heap, and "
            "this build names no board\n",
            mtlc_target()->triple);
    return 0;
  }
  fprintf(stderr,
          "Error: --safe on the %s target has no runtime to report a "
          "violation to; its checks call into the shadow map the runtime "
          "owns, and a freestanding image links no library\n",
          mtlc_target()->triple);
  return 1;
}

static int mettle_trace_refused(const CompilerOptions *options) {
  if (!options->record_trace ||
      (mtlc_target()->arch != MTLC_TARGET_ARCH_RISCV64 &&
       mtlc_target()->arch != MTLC_TARGET_ARCH_RISCV32) ||
      mtlc_target_is_riscv_linux(mtlc_target())) {
    return 0;
  }
  fprintf(stderr,
          "Error: --record-trace on the %s target has no trace writer: "
          "a board has no file to write the trace to\n",
          mtlc_target()->triple);
  return 1;
}

static int mettle_target_refused(const CompilerOptions *options,
                                 const DriverFlags *flags) {
  return mettle_safe_refused(options, flags->build_executable ||
                                          options->live_patch_target != NULL) ||
         mettle_trace_refused(options);
}

static int mettle_kernel_target(void) {
  const MtlcTarget *target = mtlc_target();
  return target->os == MTLC_TARGET_OS_NONE &&
         (target->arch == MTLC_TARGET_ARCH_X86_64 ||
          target->arch == MTLC_TARGET_ARCH_AARCH64);
}

static int mettle_elf_option_misplaced(CompilerOptions *options) {
  int riscv = mtlc_target()->arch == MTLC_TARGET_ARCH_RISCV64 ||
              mtlc_target()->arch == MTLC_TARGET_ARCH_RISCV32;
  if (options->image_container == METTLE_IMAGE_EFI &&
      !mtlc_target_is_uefi(mtlc_target())) {
    fprintf(stderr,
            "Error: --emit-efi writes a UEFI application, which runs under "
            "UEFI firmware's calling convention; build it with --target "
            "x86_64-uefi or --target aarch64-uefi\n");
    return 1;
  }
  if (options->image_container == METTLE_IMAGE_EFI &&
      mtlc_target()->image_base_set) {
    fprintf(stderr, "Error: the firmware chooses where a UEFI application "
                    "loads and relocates it there; drop --image-base\n");
    return 1;
  }
  if (mtlc_target_is_uefi(mtlc_target()) &&
      options->image_container != METTLE_IMAGE_EFI &&
      (options->flat_output || options->elf_output)) {
    fprintf(stderr,
            "Error: %s builds a UEFI application; write it with --emit-efi "
            "<file>\n",
            mtlc_target()->triple);
    return 1;
  }
  if (!options->elf_output || riscv) {
    return 0;
  }
  if (mettle_kernel_target() && !options->flat_output) {
    options->flat_output = options->elf_output;
    options->elf_output = NULL;
    options->image_container = METTLE_IMAGE_ELF;
    options->emit_object = 1;
    return 0;
  }
  if (mettle_kernel_target()) {
    fprintf(stderr, "Error: an %s build writes one image; give --emit-flat "
                    "or --emit-elf\n",
            mtlc_target()->triple);
    return 1;
  }
  fprintf(stderr,
          "Error: --emit-elf writes a linked ELF image for a RISC-V board, "
          "x86_64-none or aarch64-none, and %s is none of them\n",
          mtlc_target()->triple);
  return 1;
}

static int mettle_pie_misplaced(const CompilerOptions *options,
                                const DriverFlags *flags) {
  if (!options->pie || (flags->build_executable &&
                        mtlc_target_is_riscv_linux(mtlc_target()))) {
    return 0;
  }
  fprintf(stderr, "Error: --pie builds a position-independent executable "
                  "for riscv64-linux or riscv32-linux; give it with --build "
                  "and one of those targets\n");
  return 1;
}

static int mettle_riscv_library_misplaced(const CompilerOptions *options,
                                          const DriverFlags *flags) {
  if (!options->riscv_archive_output && !options->riscv_header_output) {
    return 0;
  }
  if (compile_targets_riscv() && !flags->build_executable &&
      !options->flat_output) {
    return 0;
  }
  fprintf(stderr, "Error: --emit-lib and --emit-header describe a RISC-V "
                  "library object; give them with a riscv32 or riscv64 "
                  "--target, without --build or --emit-flat\n");
  return 1;
}

static int mettle_flat_only(const CompilerOptions *options) {
  if (mtlc_target_is_object_capable(mtlc_target()) || options->flat_output) {
    return 0;
  }
  if (compile_targets_riscv() &&
      (options->test_mode || options->trace_function ||
       ir_theorem_stop_after())) {
    return 0;
  }
  return !compile_targets_riscv() ||
         !(options->explain_view || options->riscv_library);
}

static int mettle_arm64_target_failed(const CompilerOptions *options) {
  char error[256];
  if ((!options->emit_arm64 && !options->emit_arm64_obj) ||
      options->target_triple ||
      mtlc_target()->arch == MTLC_TARGET_ARCH_AARCH64 ||
      mtlc_target_select("aarch64-linux", error, sizeof(error))) {
    return 0;
  }
  fprintf(stderr, "Error: %s\n", error);
  return 1;
}

static int mettle_check_target_options(CompilerOptions *options,
                                       DriverFlags *flags) {
  if (mettle_arm64_target_failed(options)) {
    free((void *)options->import_directories);
    free((void *)options->link_arguments);
    return 1;
  }
  if (mettle_elf_option_misplaced(options)) {
    free((void *)options->import_directories);
    free((void *)options->link_arguments);
    return 1;
  }
  if (mettle_riscv_library_misplaced(options, flags)) {
    free((void *)options->import_directories);
    free((void *)options->link_arguments);
    return 1;
  }
  if (options->flat_output && flags->build_executable) {
    fprintf(stderr,
            "Error: --emit-flat writes the linked image itself; drop --build\n");
    free((void *)options->import_directories);
    free((void *)options->link_arguments);
    return 1;
  }

  if (mettle_flat_only(options)) {
    fprintf(stderr,
            "Error: the %s target emits a flat image only; add --emit-flat "
            "<file> (and %s--image-base <addr>)\n",
            mtlc_target()->triple,
            compile_targets_riscv() ? "--board <name> or " : "");
    free((void *)options->import_directories);
    free((void *)options->link_arguments);
    return 1;
  }

  if (flags->build_executable && mtlc_target()->explicit_triple &&
      !mtlc_target_is_riscv_linux(mtlc_target())) {
    const MtlcTarget *target = mtlc_target();
    if (target->freestanding) {
      fprintf(stderr,
              "Error: --build links against the host runtime, which the %s "
              "target has none of; emit the image with --emit-flat, or the "
              "object with --emit-obj and link it yourself\n",
              target->triple);
      free((void *)options->import_directories);
      free((void *)options->link_arguments);
      return 1;
    }
    if (target->os != mtlc_target_host_os()) {
      fprintf(stderr,
              "Error: --build for %s has to run that machine's linker against "
              "that machine's runtime, and neither is here; emit the object "
              "with --emit-obj and link it on a %s host\n",
              target->triple, mtlc_target_os_name(target->os));
      free((void *)options->import_directories);
      free((void *)options->link_arguments);
      return 1;
    }
    if (target->arch != mtlc_target_host_arch()) {
      fprintf(stderr,
              "Error: --build for %s needs an %s linker and runtime, and this "
              "host is %s; emit the object with --emit-obj and link it on an "
              "%s %s host\n",
              target->triple, mtlc_target_arch_name(target->arch),
              mtlc_target_arch_name(mtlc_target_host_arch()),
              mtlc_target_arch_name(target->arch),
              mtlc_target_os_name(target->os));
      free((void *)options->import_directories);
      free((void *)options->link_arguments);
      return 1;
    }
  }

  if (mtlc_target()->image_base_set && !options->flat_output) {
    if (!flags->build_executable) {
      fprintf(stderr,
              "Error: --image-base says where a linked image loads, and this "
              "compile produces a relocatable object; add --build, or "
              "--emit-flat <file> for a raw image\n");
      free((void *)options->import_directories);
      free((void *)options->link_arguments);
      return 1;
    }
    {
      uint64_t base = mtlc_target()->image_base;
      uint64_t alignment =
          mtlc_target()->format == BINARY_TARGET_FORMAT_COFF_WIN64 ? 0x10000u
                                                                   : 0x1000u;
      if (base % alignment) {
        fprintf(stderr,
                "Error: --image-base 0x%llx is not aligned to 0x%llx, which is "
                "the boundary a %s image loads on\n",
                (unsigned long long)base, (unsigned long long)alignment,
                mtlc_target()->format == BINARY_TARGET_FORMAT_COFF_WIN64
                    ? "PE"
                    : "ELF");
        free((void *)options->import_directories);
        free((void *)options->link_arguments);
        return 1;
      }
    }
  }

  if (mettle_target_refused(options, flags)) {
    free((void *)options->import_directories);
    free((void *)options->link_arguments);
    return 1;
  }
  mettle_note_riscv_debug(options, flags->build_executable);
  mettle_freestanding_stack_trace(options);
  if (mettle_check_effects_refused(options) ||
      mettle_riscv_linux_archives(options)) {
    free((void *)options->import_directories);
    free((void *)options->link_arguments);
    return 1;
  }

  if (options->emit_ptx && !flags->gpu_arch_explicit &&
      detect_host_gpu_ptx_target(flags->detected_ptx_target,
                                 sizeof(flags->detected_ptx_target))) {
    options->ptx_target = flags->detected_ptx_target;
  }

  if (options->emit_ptx && !flags->ptx_version_explicit) {
    int driver_major = 0, driver_minor = 0;
    if (gpu_detect_ptx_isa(&driver_major, &driver_minor) &&
        (driver_major < options->ptx_isa_major ||
         (driver_major == options->ptx_isa_major &&
          driver_minor < options->ptx_isa_minor))) {
      options->ptx_isa_major = driver_major;
      options->ptx_isa_minor = driver_minor;
    }
  }

  if (options->tracy && !flags->build_executable) {
    fprintf(stderr, "Error: --tracy requires --build\n");
    free((void *)options->import_directories);
    free((void *)options->link_arguments);
    return 1;
  }

  if (options->gpu_tiers && flags->gpu_arch_explicit) {
    fprintf(stderr,
            "Error: --gpu-tiers names every target the build is for, so it "
            "does not go with --gpu-arch\n");
    free((void *)options->import_directories);
    free((void *)options->link_arguments);
    return 1;
  }

  if (options->emit_arm64_obj && options->emit_arm64) {
    fprintf(stderr,
            "Error: --emit-arm64 (self-contained AArch64 executable) and "
            "--emit-arm64-obj (AArch64 relocatable object) are different "
            "outputs; pick one\n");
    free((void *)options->import_directories);
    free((void *)options->link_arguments);
    return 1;
  }

#if !defined(__aarch64__) && !defined(_M_ARM64)
  if (options->emit_arm64_obj && flags->build_executable) {
    fprintf(stderr,
            "Error: --emit-arm64-obj cannot be combined with --build on an "
            "x86-64 host: the object is AArch64 and this host's linker cannot "
            "link it. Link it on an ARM machine, or use --emit-arm64 for a "
            "self-contained executable\n");
    free((void *)options->import_directories);
    free((void *)options->link_arguments);
    return 1;
  }
#endif

  return 0;
}

static int mettle_check_options(CompilerOptions *options, DriverFlags *flags) {
  if (mettle_pie_misplaced(options, flags)) {
    free((void *)options->import_directories);
    free((void *)options->link_arguments);
    return 1;
  }
  return mettle_check_target_options(options, flags);
}

static int run_tool_subcommand(int argc, char **argv, int *exit_code) {
  if (strcmp(argv[1], "pkg") == 0) {
    *exit_code = mettle_pkg_main(argc, argv, METTLE_VERSION);
    return 1;
  }
  if (strcmp(argv[1], "live") == 0) {
    *exit_code = mettle_live_main(argc, argv);
    return 1;
  }
  if (strcmp(argv[1], "translate") == 0) {
    *exit_code = mettle_translate_main(argc, argv);
    return 1;
  }
  if (strcmp(argv[1], "run") == 0) {
    char *self_path = get_executable_path(argv[0]);
    *exit_code = mettle_run_main(argc, argv, self_path ? self_path : argv[0]);
    free(self_path);
    return 1;
  }
  return 0;
}

static int main_explain_command(int *argc, char **argv,
                                CompilerOptions *options, int *exit_code) {
  int target;
  size_t n;
  if (strcmp(argv[1], "explain") != 0) {
    return 0;
  }
  target = *argc >= 3 ? mettle_explain_is_view_target(argv[2]) : 0;
  if (target == 0) {
    *exit_code = *argc >= 4 ? explain_rule_code(argv[2], argv[3])
                            : mettle_explain_error_code(*argc >= 3 ? argv[2]
                                                                   : NULL);
    return 1;
  }
  if (target < 0) {
    *exit_code = 1;
    return 1;
  }
  n = strlen(argv[2]);
  if (n > 5 && strcmp(argv[2] + n - 5, ".json") == 0) {
    *exit_code = mettle_explain_report_file(*argc - 2, argv + 2);
    return 1;
  }
  options->explain_view = 1;
  options->explain_view_key = mettle_explain_build_key(*argc - 3, argv + 3);
  for (int i = 1; i + 1 < *argc; i++) {
    argv[i] = argv[i + 1];
  }
  (*argc)--;
  return 0;
}

static int drop_subcommand_word(int argc, char *argv[]) {
  for (int i = 1; i + 1 < argc; i++) {
    argv[i] = argv[i + 1];
  }
  return argc - 1;
}

static int check_trace_arguments(int argc, char *argv[],
                                 CompilerOptions *options) {
  if (argc < 4) {
    fprintf(stderr,
            "usage: mettle check-trace <file.mettle> <trace>\n"
            "  runs the file's `@rule` functions over `Trace` against a "
            "run --record-trace wrote down\n");
    return -1;
  }
  options->check_trace_path = argv[3];
  argv[1] = argv[2];
  for (int k = 4; k < argc; k++) {
    argv[k - 2] = argv[k];
  }
  return argc - 2;
}

static int isa_arguments(int argc, char *argv[], CompilerOptions *options,
                         int verb_given) {
  static char *rest[64];
  int first;
  if (verb_given) {
    if (argc < 4) {
      fprintf(stderr,
              "usage: mettle isa check <isa.mettle>\n"
              "       mettle isa asm <isa.mettle> <program.asm> -o <image> "
              "[--elf] [--origin ADDR]\n"
              "       mettle isa disasm <isa.mettle> <image> [--base ADDR] "
              "[--raw]\n"
              "       mettle isa corpus <isa.mettle> -o <dir> [--count N]\n"
              "       mettle isa emulator <isa.mettle> [-o <exe>]\n"
              "       mettle emulate <isa.mettle> <image> [--stats] [--steps "
              "N]\n");
      return -1;
    }
    options->isa_verb = argv[2];
    argv[1] = argv[3];
    first = 4;
  } else {
    options->isa_verb = "emulate";
    argv[1] = argv[2];
    first = 3;
  }
  options->isa_argc = 0;
  for (int i = first; i < argc && options->isa_argc < 64; i++) {
    rest[options->isa_argc++] = argv[i];
  }
  options->isa_argv = rest;
  return 2;
}

static int machine_arguments(int argc, char *argv[],
                             CompilerOptions *options) {
  if (strcmp(argv[1], "machine") == 0) {
    options->machine_mode = 1;
  } else {
    options->emulate_mode = 1;
  }
  argc = drop_subcommand_word(argc, argv);
  if (argc < 2) {
    fprintf(stderr,
            "usage: mettle machine <file.mettle>   prints the machine the "
            "file describes\n"
            "       mettle emulate <file.mettle>   assembles PROGRAM into "
            "that machine's encoding, decodes it back, and runs it\n");
    return -1;
  }
  return argc;
}

static int names_described_machine(const char *word) {
  return strcmp(word, "isa") == 0 || strcmp(word, "machine") == 0 ||
         strcmp(word, "emulate") == 0;
}

static int described_machine_arguments(int argc, char *argv[],
                                       CompilerOptions *options) {
  int names_isa = strcmp(argv[1], "isa") == 0;
  if (names_isa || (strcmp(argv[1], "emulate") == 0 && argc >= 4)) {
    return isa_arguments(argc, argv, options, names_isa);
  }
  return machine_arguments(argc, argv, options);
}

static int live_undo_main(const char *patch) {
  LivePatchSummary summary;
  char *live_error = NULL;
  if (!live_build_undo(patch, &summary, &live_error)) {
    fprintf(stderr, "Error: %s\n",
            live_error ? live_error : "Failed to undo a live patch");
    free(live_error);
    return 1;
  }
  printf("Patch %u undoes patch %u\n", summary.patch_index, summary.undone);
  return 0;
}

static int prove_subcommand_arguments(int argc, char *argv[]) {
  if (argc < 3) {
    fprintf(stderr, "usage: mettle prove <file.mettle> [--goals] "
                    "[--interactive <theorem>]\n"
                    "  checks every theorem in the program and reports each "
                    "one; --goals prints\n"
                    "  the goals after every tactic, --interactive reads more "
                    "tactics for one\n"
                    "  theorem from standard input\n");
    return -1;
  }
  IRTheoremOptions theorem_options;
  memset(&theorem_options, 0, sizeof(theorem_options));
  theorem_options.report = 1;
  theorem_options.stop_after = 1;
  int kept = 2;
  for (int i = 2; i < argc; i++) {
    if (strcmp(argv[i], "--goals") == 0) {
      theorem_options.show_goals = 1;
    } else if (strcmp(argv[i], "--interactive") == 0 && i + 1 < argc) {
      theorem_options.interactive = argv[++i];
    } else {
      argv[kept++] = argv[i];
    }
  }
  ir_theorem_set_options(&theorem_options);
  argv[1] = argv[2];
  return split_subcommand_flags(kept, argv, 3, NULL, &(int){0});
}

static int prove_compiler_main(int argc, char *argv[]) {
  int verbose = argc <= 2 || strcmp(argv[2], "--quiet") != 0;
  printf("Peephole identities in src/ir/optimizer/ir_optimize_rewrite.c, "
         "proved against the IR semantics of src/ir/ir_interp.c:\n");
  int identities_ok = ir_smt_prove_identity_table(stdout, verbose);
  printf("\nDivision by a constant as lowered to MIR in "
         "src/codegen/binary/mir_lower.c, proved against the same "
         "semantics:\n");
  int division_ok = mir_prove_divmod_lowering(stdout, verbose);
  printf("\nMultiplication by a constant as classified in "
         "src/codegen/binary/strength_rules.c:\n");
  int strength_ok = mir_prove_strength_table(stdout, verbose);
  return identities_ok && division_ok && strength_ok ? 0 : 1;
}

static void mettle_name_riscv_flat_sidecars(CompilerOptions *options,
                                            int output_named,
                                            char **object_output_filename) {
  if (output_named || *object_output_filename || !options->flat_output ||
      !compile_targets_riscv()) {
    return;
  }
  *object_output_filename = replace_extension(options->flat_output, ".o");
  if (*object_output_filename &&
      strcmp(*object_output_filename, options->flat_output) != 0) {
    options->output_filename = *object_output_filename;
  }
}

static int compiler_main(int argc, char *argv[]);

int main(int argc, char *argv[]) {
  return mettle_compiler_run_on_stack(compiler_main, argc, argv,
                                      METTLE_COMPILER_STACK_BYTES);
}

static int compiler_main(int argc, char *argv[]) {
  CompilerOptions options = {0};
  parser_set_stack_bytes(mettle_compiler_stack_bytes());
  g_compiler_argc = argc;
  g_compiler_argv = argv;
  mettle_compiler_crash_install(argc, argv);
  mettle_function_jobs_allow_threads(1);
  mettle_compiler_self_profile_start();
  char *auto_stdlib_directory = NULL;
  char *auto_runtime_directory = NULL;
  char *build_output_filename = NULL;
  char *object_output_filename = NULL;
  DriverFlags flags = {0};
  options.emit_object = 1;
  options.generate_crash_report = 1;
  options.output_filename = default_object_output_filename();
  options.debug_format = "dwarf";
  options.ptx_target = "sm_121a";
  options.ptx_isa_major = 8;
  options.ptx_isa_minor = 8;

  if (argc >= 2) {
    if (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0 ||
        strcmp(argv[1], "version") == 0) {
      printf("mettle %s\n", METTLE_VERSION);
      printf("host: %s\n", host_arch_name());
      printf("target: %s\n", host_target_summary());
      return 0;
    }
    if (strcmp(argv[1], "--gpu-info") == 0 || strcmp(argv[1], "gpu") == 0) {
      return report_gpu_info(options.ptx_target, options.ptx_isa_major,
                             options.ptx_isa_minor);
    }
    if (strcmp(argv[1], "--decode-crash") == 0) {
      if (argc != 3) {
        fprintf(stderr, "usage: mettle --decode-crash IMAGE < report\n");
        return 1;
      }
      return riscv_crash_decode(argv[2], stdin, stdout);
    }
    if (strcmp(argv[1], "help") == 0) {
      return print_help_topic(argv[0], argv[0], argc >= 3 ? argv[2] : NULL);
    }
    if (strcmp(argv[1], "tune") == 0) {
      char *self_path = get_executable_path(argv[0]);
      int tuned = mettle_tune_main(argc - 1, argv + 1,
                                   self_path ? self_path : argv[0]);
      free(self_path);
      return tuned;
    }
    int tool_exit_code = 0;
    if (run_tool_subcommand(argc, argv, &tool_exit_code)) {
      return tool_exit_code;
    }
    int explain_exit = 0;
    if (main_explain_command(&argc, argv, &options, &explain_exit)) {
      return explain_exit;
    }
    if (strcmp(argv[1], "check") == 0) {
      options.check_mode = 1;
      argc = drop_subcommand_word(argc, argv);
      if (argc < 2) {
        fprintf(stderr, "usage: mettle check <file.mettle>\n"
                        "  reports every error and warning and writes no "
                        "file\n");
        return 1;
      }
    }
    if (strcmp(argv[1], "expand") == 0) {
      options.expand_mode = 1;
      argc = drop_subcommand_word(argc, argv);
      if (argc < 2) {
        fprintf(stderr, "usage: mettle expand <file.mettle>\n");
        return 1;
      }
    }
    if (strcmp(argv[1], "check-trace") == 0) {
      argc = check_trace_arguments(argc, argv, &options);
      if (argc < 0) {
        return 1;
      }
    }
    if (names_described_machine(argv[1])) {
      argc = described_machine_arguments(argc, argv, &options);
      if (argc < 0) {
        return 1;
      }
    }
    if (strcmp(argv[1], "smt") == 0) {
      return smtlib_main(argc - 2, argv + 2);
    }
    if (strcmp(argv[1], "prove") == 0) {
      argc = prove_subcommand_arguments(argc, argv);
      if (argc < 0) {
        return 1;
      }
    }
    if (strcmp(argv[1], "prove-compiler") == 0) {
      return prove_compiler_main(argc, argv);
    }
    if (strcmp(argv[1], "why") == 0) {
      if (argc < 5) {
        fprintf(stderr,
                "usage: mettle why <file.mettle> <function> <effect>\n"
                "       mettle why <file.mettle> <line[:column]> <type>\n"
                "  prints the chain that established a fact this build "
                "rested on\n");
        return 1;
      }
      options.why_mode = 1;
      options.why_subject = argv[3];
      options.why_what = argv[4];
      argv[1] = argv[2];
      argc = split_subcommand_flags(argc, argv, 5, NULL, &(int){0});
    }
    if (strcmp(argv[1], "--live-undo") == 0 && argc >= 3) {
      return live_undo_main(argv[2]);
    }
    if (strcmp(argv[1], "swap-check") == 0) {
      options.swap_check_mode = 1;
      for (int i = 1; i + 1 < argc; i++) {
        argv[i] = argv[i + 1];
      }
      argc--;
      if (argc < 2) {
        fprintf(stderr,
                "usage: mettle swap-check <file.mettle> --old <fn> --new <fn>\n");
        return 1;
      }
    }
    if (strcmp(argv[1], "target") == 0) {
      MtlcTargetDescription description;
      char error[256];
      if (argc < 3) {
        fprintf(stderr, "usage: mettle target <triple>   (prints the target's "
                        "description as Mettle; known targets: %s)\n",
                mtlc_target_triple_list());
        return 1;
      }
      if (!mtlc_target_description_of(argv[2], &description, error,
                                      sizeof(error))) {
        fprintf(stderr, "Error: %s\n", error);
        return 1;
      }
      mtlc_target_print_description(stdout, &description);
      return 0;
    }
    if (argc >= 3 &&
        (strcmp(argv[2], "--help") == 0 || strcmp(argv[2], "-h") == 0)) {
      static const char *const topics[][2] = {
          {"test", "test"},       {"trace", "trace"}, {"check", "diagnostics"},
          {"run", "build"},       {"prove", "verify"}, {"pkg", "pkg"}};
      for (size_t t = 0; t < sizeof(topics) / sizeof(topics[0]); t++) {
        if (strcmp(argv[1], topics[t][0]) == 0) {
          return print_help_topic(argv[0], argv[0], topics[t][1]);
        }
      }
    }
    if (strcmp(argv[1], "test") == 0) {
      options.test_mode = 1;
      for (int i = 1; i + 1 < argc; i++) {
        argv[i] = argv[i + 1];
      }
      argc--;
      if (argc < 2) {
        fprintf(stderr, "usage: mettle test <file.mettle> [--filter=SUBSTR]\n");
        return 1;
      }
    } else if (strcmp(argv[1], "trace") == 0) {
      if (argc < 4) {
        fprintf(stderr,
                "usage: mettle trace <file.mettle> <function> [args...]\n"
                "  int/float parameters take the CLI values in order; pointer\n"
                "  parameters get a synthesized buffer\n");
        return 1;
      }
      const char **trace_positional = malloc((size_t)argc * sizeof(char *));
      int trace_positional_count = 0;
      if (!trace_positional) {
        return 1;
      }
      options.trace_function = argv[3];
      argv[1] = argv[2];
      argc = split_subcommand_flags(argc, argv, 4, trace_positional,
                                    &trace_positional_count);
      options.trace_args = (const char *const *)trace_positional;
      options.trace_arg_count = (size_t)trace_positional_count;
    }
    if (strcmp(argv[1], "docs") == 0) {
      return print_docs_command(argv[0], argc >= 3 ? argv[2] : NULL);
    }
  }

  {
    int early = parse_arguments(&options, &flags, argc, argv);
    if (early >= 0) {
      return early;
    }
  }

  if (!options.input_filename) {
    fprintf(stderr, "Error: No input file specified.\n");
    print_usage(argv[0]);
    free((void *)options.import_directories);
    free((void *)options.link_arguments);
    return 1;
  }

  if (!options.stdlib_directory) {
    auto_stdlib_directory = infer_default_stdlib_directory(argv[0]);
    if (auto_stdlib_directory) {
      options.stdlib_directory = auto_stdlib_directory;
    }
  }

  if (!load_target_description(&options)) {
    free((void *)options.import_directories);
    free((void *)options.link_arguments);
    free(auto_stdlib_directory);
    return 1;
  }
  if (options.report_target) {
    const MtlcTargetDescription *current = mtlc_target_current_description();
    if (current) {
      mtlc_target_print_description(stdout, current);
    }
  }

  {
    int target_status = mettle_check_options(&options, &flags);
    if (target_status != 0) {
      free(auto_stdlib_directory);
      return target_status;
    }
  }
  if (flags.build_executable) {
    options.emit_object = 1;
    if (!flags.linker_mode_explicit) {
      options.linker_mode = LINKER_MODE_INTERNAL;
    }
  }

  auto_runtime_directory = infer_default_runtime_directory(argv[0]);
  options.runtime_directory = auto_runtime_directory;

  if (options.ml_opt) {
    ml_opt_set_default_paths(argv[0]);
  }

  BinaryTargetFormat host_format = mtlc_target()->format;
  int elf_build = host_format == BINARY_TARGET_FORMAT_ELF_X64 ||
                  host_format == BINARY_TARGET_FORMAT_ELF_ARM64 ||
                  host_format == BINARY_TARGET_FORMAT_MACHO_X64 ||
                  host_format == BINARY_TARGET_FORMAT_MACHO_ARM64;
  elf_build |= mtlc_target_is_riscv_linux(mtlc_target());

  if (options.live && host_format != BINARY_TARGET_FORMAT_COFF_WIN64 &&
      host_format != BINARY_TARGET_FORMAT_ELF_X64) {
    fprintf(stderr,
            "Error: --live builds are Windows and Linux x64 only for now\n");
    return 1;
  }
  if (options.live_patch_target) {
    static char live_object_path[1024];
    if (flags.build_executable) {
      fprintf(stderr, "Error: --live-patch builds a patch, not an executable; "
                      "drop --build\n");
      return 1;
    }
    snprintf(live_object_path, sizeof(live_object_path), "%s.live.obj",
             options.live_patch_target);
    options.output_filename = live_object_path;
    options.emit_object = 1;
  }

  if (flags.build_executable) {
    if (!elf_build && (options.shared_library_count > 0u ||
                       options.export_dynamic || options.runpath_count > 0u ||
                       options.dynamic_linker)) {
      fprintf(stderr,
              "Error: -l, -L, --rpath, --export-dynamic "
              "and --dynamic-linker are ELF options; a PE build takes its "
              "libraries through --link-arg\n");
      free((void *)options.import_directories);
      free((void *)options.link_arguments);
      free((void *)options.shared_libraries);
      free((void *)options.library_search_paths);
      free((void *)options.runpaths);
      free(auto_stdlib_directory);
      free(auto_runtime_directory);
      return 1;
    }
    if (options.static_link && mettle_elf_dynamic_link_requested(&options)) {
      fprintf(stderr,
              "Error: --static and shared libraries ask for opposite images; "
              "drop one\n");
      free((void *)options.import_directories);
      free((void *)options.link_arguments);
      free((void *)options.shared_libraries);
      free((void *)options.library_search_paths);
      free((void *)options.runpaths);
      free(auto_stdlib_directory);
      free(auto_runtime_directory);
      return 1;
    }
    if (options.musl_link) {
      fprintf(stderr,
              "Error: --musl is not available in owned runtime mode because "
              "Mettle does not link a C library\n");
      free((void *)options.import_directories);
      free((void *)options.link_arguments);
      free(auto_stdlib_directory);
      free(auto_runtime_directory);
      return 1;
    }
    for (size_t i = 0; i < options.link_argument_count; i++) {
      if (mettle_link_argument_uses_forbidden_runtime(
              options.link_arguments[i])) {
        fprintf(stderr,
                "Error: --link-arg '%s' names a forbidden C or compiler "
                "runtime\n",
                options.link_arguments[i]);
        free((void *)options.import_directories);
        free((void *)options.link_arguments);
        free(auto_stdlib_directory);
        free(auto_runtime_directory);
        return 1;
      }
    }
#ifndef _WIN32
    if (!elf_build) {
      fprintf(stderr,
              "Error: --build is supported on Windows and Linux (ELF) only\n");
      free((void *)options.import_directories);
      free((void *)options.link_arguments);
      free(auto_stdlib_directory);
      free(auto_runtime_directory);
      return 1;
    }
    options.emit_object = 1;
#else
    if (!auto_runtime_directory) {
      fprintf(stderr,
              "Error: Could not locate bundled runtime directory for --build\n");
      free((void *)options.import_directories);
      free((void *)options.link_arguments);
      free(auto_stdlib_directory);
      free(auto_runtime_directory);
      return 1;
    }
#endif
    if (flags.output_filename_explicit) {
      build_output_filename = strdup(options.output_filename);
    } else if (!elf_build && options.shared_output) {
      build_output_filename =
          replace_extension(options.input_filename, ".dll");
    } else {
      build_output_filename = default_executable_filename(options.input_filename);
    }
    if (!build_output_filename) {
      fprintf(stderr,
              "Error: Could not choose an output name for '%s'. Pass -o "
              "<name>\n",
              options.input_filename ? options.input_filename : "");
      free((void *)options.import_directories);
      free((void *)options.link_arguments);
      free(auto_stdlib_directory);
      free(auto_runtime_directory);
      return 1;
    }

    object_output_filename = mettle_object_filename_for(build_output_filename);
    if (!object_output_filename) {
      fprintf(stderr, "Error: Failed to determine object output path\n");
      free(build_output_filename);
      free((void *)options.import_directories);
      free((void *)options.link_arguments);
      free(auto_stdlib_directory);
      free(auto_runtime_directory);
      return 1;
    }
    options.output_filename = object_output_filename;
  }
  mettle_name_riscv_flat_sidecars(&options, flags.output_filename_explicit,
                                  &object_output_filename);

  options.building_executable =
      flags.build_executable || options.live_patch_target != NULL;

  if (options.explain_view) {
    int viewed = mettle_explain_view(&options);
    free(build_output_filename);
    free(object_output_filename);
    free((void *)options.import_directories);
    free((void *)options.link_arguments);
    free(auto_stdlib_directory);
    free(auto_runtime_directory);
    return viewed;
  }

  double command_profile_start =
      options.profile ? compiler_profile_now_ms() : 0.0;
  int result =
      compile_file(options.input_filename, options.output_filename, &options);
  if (result == 0 && options.live_patch_target) {
    live_write_file_list(options.live_patch_target, options.input_filename);
    LivePatchSummary summary;
    char *live_error = NULL;
    live_set_patch_tick(options.live_at_tick > 0
                            ? (uint64_t)options.live_at_tick
                            : 0u);
    if (!live_build_patch(options.output_filename, options.live_patch_target,
                          options.live_patch_all, &summary, &live_error)) {
      fprintf(stderr, "Error: %s\n",
              live_error ? live_error : "Failed to build a live patch");
      if (summary.names[0]) {
        fprintf(stderr, "  The patch was to replace: %s\n", summary.names);
      }
      result = 1;
    } else if (summary.patch_index == 0u) {
      printf("No function changed\n");
    } else {
      printf("Patch %u: %s (%zu bytes", summary.patch_index, summary.names,
             summary.blob_size);
      if (summary.new_globals) {
        printf(", %zu new global%s", summary.new_globals,
               summary.new_globals == 1u ? "" : "s");
      }
      if (summary.converted_globals) {
        printf(", %zu global%s converted to a new layout",
               summary.converted_globals,
               summary.converted_globals == 1u ? "" : "s");
      }
      if (summary.converted_types) {
        printf(", %zu heap type%s converted to a new layout",
               summary.converted_types,
               summary.converted_types == 1u ? "" : "s");
      }
      if (summary.at_tick) {
        printf(", at tick %llu", (unsigned long long)summary.at_tick);
      }
      printf(")\n");
      if (summary.moving[0]) {
        printf("  running frames of %s move to the new code at the next "
               "statement that can reach a quiesce point\n",
               summary.moving);
      }
      if (summary.running[0]) {
        printf("  %s %s running at the quiesce point and %s the old code "
               "until %s next called\n",
               summary.running, strchr(summary.running, ',') ? "are" : "is",
               strchr(summary.running, ',') ? "keep" : "keeps",
               strchr(summary.running, ',') ? "they are" : "it is");
      }
    }
    free(live_error);
    remove(options.output_filename);
  } else if (result == 0 && flags.build_executable) {
    double build_profile_start =
        options.profile ? compiler_profile_now_ms() : 0.0;
    result = mettle_link_built_executable(&options, build_output_filename,
                                          auto_runtime_directory);
    if (!flags.emit_object_explicit && object_output_filename) {
      remove(object_output_filename);
    }
    if (result == 0 && !g_link_output_ownership_verified) {
      char ownership_error[256];
      int owned =
          mettle_elf_dynamic_link_requested(&options)
              ? mettle_verify_owned_dynamic_executable(build_output_filename,
                                                       ownership_error,
                                                       sizeof(ownership_error))
              : mettle_verify_owned_executable(build_output_filename,
                                               ownership_error,
                                               sizeof(ownership_error));
      if (!owned) {
        fprintf(stderr,
                "Error: Refusing linked output '%s': %s\n",
                build_output_filename, ownership_error);
        remove(build_output_filename);
        result = 1;
      }
    }
    if (result == 0 && !flags.quiet_build) {
      if (options.shared_output) {
        printf("Built shared library '%s'\n", build_output_filename);
      } else {
        printf("Built executable '%s'\n", build_output_filename);
      }
    }
    if (options.profile) {
      fprintf(stderr, "Executable build profile%s:\n",
              result == 0 ? "" : " (failed)");
      fprintf(stderr, "  %-20s %9.3f ms\n", "assemble/link",
              compiler_profile_now_ms() - build_profile_start);
    }
  } else if (result == 0) {
    mettle_note_runtime_objects(&options, auto_runtime_directory);
  }
  if (options.profile) {
    fprintf(stderr, "Command profile%s:\n", result == 0 ? "" : " (failed)");
    fprintf(stderr, "  %-20s %9.3f ms\n", "total",
            compiler_profile_now_ms() - command_profile_start);
  }
  free((void *)options.import_directories);
  free((void *)options.link_arguments);
  free((void *)options.shared_libraries);
  free((void *)options.library_search_paths);
  free((void *)options.runpaths);
  free(auto_stdlib_directory);
  free(auto_runtime_directory);
  free(build_output_filename);
  free(object_output_filename);
  if (mettle_env_flag("METTLE_FULL_CLEANUP")) {
    string_intern_clear();
  }
  mettle_compiler_self_profile_report();
  return result;
}

static int compile_read_source(const char *filename, char **out_source) {
  *out_source = read_file(filename);
  if (!*out_source) {
    fprintf(stderr, "Error: Could not read file '%s'\n", filename);
    return 0;
  }
  return 1;
}

static int compile_lex_and_parse(Parser *parser, ErrorReporter *error_reporter,
                                 ASTNode **out_program) {
  *out_program = parser_parse_program(parser);
  if (!*out_program || parser->had_error ||
      error_reporter_has_errors(error_reporter)) {
    if (error_reporter_has_errors(error_reporter)) {
      error_reporter_print_errors(error_reporter);
    } else {
      fprintf(stderr, "Parse error: %s\n",
              parser->error_message ? parser->error_message : "Unknown error");
    }
    return 0;
  }
  return 1;
}

static int compile_resolve_imports(ASTNode *program, const char *input_filename,
                                   ErrorReporter *error_reporter,
                                   ImportResolverOptions *import_options) {
  if (!resolve_imports_with_options(program, input_filename, error_reporter,
                                    import_options)) {
    if (error_reporter_has_errors(error_reporter)) {
      error_reporter_print_errors(error_reporter);
    } else {
      fprintf(stderr, "Import resolution error\n");
    }
    return 0;
  }
  return 1;
}

static int compile_monomorphize(ASTNode *program,
                                ErrorReporter *error_reporter) {
  if (!static_init_wrap_program(program, error_reporter)) {
    error_reporter_print_errors(error_reporter);
    return 0;
  }
  if (!monomorphize_program(program, error_reporter)) {
    if (error_reporter_has_errors(error_reporter)) {
      error_reporter_print_errors(error_reporter);
    } else {
      fprintf(stderr, "Generic monomorphization error\n");
    }
    return 0;
  }
  if (!closure_convert_program(program, error_reporter)) {
    if (error_reporter_has_errors(error_reporter)) {
      error_reporter_print_errors(error_reporter);
    } else {
      fprintf(stderr, "Closure conversion error\n");
    }
    return 0;
  }
  if (!closure_adapt_program(program, error_reporter)) {
    if (error_reporter_has_errors(error_reporter)) {
      error_reporter_print_errors(error_reporter);
    } else {
      fprintf(stderr, "Closure adaptation error\n");
    }
    return 0;
  }
  return 1;
}

static const char *expand_annotate(void *context, const ASTNode *block) {
  if (block && block->type == AST_STRUCT_DECLARATION && block->data) {
    const TypeMetaLayout *layout =
        ((const StructDeclaration *)block->data)->meta_layout;
    static char note[4096];
    size_t used = 0;
    if (!layout) {
      return NULL;
    }
    used += (size_t)snprintf(note, sizeof(note), "layout from @%s, %zu region%s:",
                             layout->written_by ? layout->written_by : "?",
                             layout->region_count,
                             layout->region_count == 1 ? "" : "s");
    for (size_t r = 0; r < layout->region_count && used < sizeof(note); r++) {
      used += (size_t)snprintf(note + used, sizeof(note) - used,
                               " [stride %zu align %zu]",
                               layout->regions[r].stride,
                               layout->regions[r].alignment);
    }
    for (size_t p = 0; p < layout->place_count && used < sizeof(note); p++) {
      const TypeMetaPlace *place = &layout->places[p];
      used += (size_t)snprintf(note + used, sizeof(note) - used,
                               " %s=%u+%zu", place->field, place->region,
                               place->offset);
      if (place->width > 0 && used < sizeof(note)) {
        used += (size_t)snprintf(note + used, sizeof(note) - used,
                                 ".%u:%u<<%u", place->bit, place->width,
                                 place->scale);
      }
    }
    if (layout->allocator && used < sizeof(note)) {
      snprintf(note + used, sizeof(note) - used, " allocated by %s",
               layout->allocator);
    }
    return note;
  }
  return type_checker_expansion_note((TypeChecker *)context, block, NULL);
}

static int explain_rule_walk(const ASTNode *node, const char *code,
                             int *found) {
  if (!node) {
    return 0;
  }
  if (node->type == AST_FUNCTION_DECLARATION && node->data) {
    const FunctionDeclaration *fd = (const FunctionDeclaration *)node->data;
    if (fd->explain_code && strcmp(fd->explain_code, code) == 0) {
      printf("%s: rule `%s`\n\n%s\n", fd->explain_code,
             fd->name ? fd->name : "?",
             fd->explain_text ? fd->explain_text : "(no text)");
      *found = 1;
    }
  }
  for (size_t i = 0; i < node->child_count; i++) {
    explain_rule_walk(node->children[i], code, found);
  }
  return *found;
}

static int explain_rule_code(const char *code, const char *path) {
  char *source = NULL;
  ErrorReporter *reporter = NULL;
  Lexer *lexer = NULL;
  Parser *parser = NULL;
  ASTNode *program = NULL;
  int found = 0;
  if (!code || !path) {
    return 1;
  }
  source = read_file(path);
  if (!source) {
    fprintf(stderr, "Error: could not read '%s'\n", path);
    return 1;
  }
  reporter = error_reporter_create(path, source);
  lexer = lexer_create(source);
  parser = lexer && reporter
               ? parser_create_with_error_reporter(lexer, reporter)
               : NULL;
  if (parser) {
    program = parser_parse_program(parser);
  }
  if (program) {
    explain_rule_walk(program, code, &found);
  }
  if (!found) {
    fprintf(stderr,
            "no rule in '%s' carries the code %s; a rule declares one with "
            "`explain %s \"...\"` after its signature\n",
            path, code, code);
  }
  if (program) {
    ast_destroy_node(program);
  }
  if (parser) {
    parser_destroy(parser);
  }
  if (lexer) {
    lexer_destroy(lexer);
  }
  if (reporter) {
    error_reporter_destroy(reporter);
  }
  free(source);
  return found ? 0 : 1;
}

static int compile_type_check(TypeChecker *type_checker, ASTNode *program,
                              ErrorReporter *error_reporter) {
  if (!type_checker_check_program(type_checker, program)) {
    if (error_reporter_has_errors(error_reporter)) {
      error_reporter_print_errors(error_reporter);
    } else {
      fprintf(stderr, "Type error: %s\n",
              type_checker->error_message ? type_checker->error_message
                                          : "Unknown error");
    }
    return 0;
  }
  return 1;
}

static IRFunction *swap_find_function(IRProgram *program, const char *name) {
  if (!program || !name) {
    return NULL;
  }
  for (size_t i = 0; i < program->function_count; i++) {
    IRFunction *fn = program->functions[i];
    if (fn && fn->name && strcmp(fn->name, name) == 0) {
      return fn;
    }
  }
  return NULL;
}

static int swap_signatures_match(const IRFunction *old_fn,
                                 const IRFunction *new_fn, char *why,
                                 size_t why_capacity) {
  if (old_fn->parameter_count != new_fn->parameter_count) {
    snprintf(why, why_capacity,
             "parameter count differs: '%s' takes %zu, '%s' takes %zu",
             old_fn->name, old_fn->parameter_count, new_fn->name,
             new_fn->parameter_count);
    return 0;
  }
  for (size_t i = 0; i < old_fn->parameter_count; i++) {
    const char *a = old_fn->parameter_types ? old_fn->parameter_types[i] : NULL;
    const char *b = new_fn->parameter_types ? new_fn->parameter_types[i] : NULL;
    if ((a == NULL) != (b == NULL) || (a && b && strcmp(a, b) != 0)) {
      snprintf(why, why_capacity,
               "parameter %zu differs: '%s' takes '%s', '%s' takes '%s'",
               i + 1, old_fn->name, a ? a : "?", new_fn->name, b ? b : "?");
      return 0;
    }
  }
  const char *ra = old_fn->return_type_name;
  const char *rb = new_fn->return_type_name;
  if ((ra == NULL) != (rb == NULL) || (ra && rb && strcmp(ra, rb) != 0)) {
    snprintf(why, why_capacity,
             "return type differs: '%s' returns '%s', '%s' returns '%s'",
             old_fn->name, ra ? ra : "?", new_fn->name, rb ? rb : "?");
    return 0;
  }
  return 1;
}

static int compile_run_swap_check(IRProgram *ir_program,
                                  const char *old_name,
                                  const char *new_name) {
  IRFunction *old_fn = swap_find_function(ir_program, old_name);
  IRFunction *new_fn = swap_find_function(ir_program, new_name);
  if (!old_fn) {
    fprintf(stderr, "swap-check: no function named '%s' in this program\n",
            old_name);
    return 1;
  }
  if (!new_fn) {
    fprintf(stderr, "swap-check: no function named '%s' in this program\n",
            new_name);
    return 1;
  }
  if (old_fn == new_fn) {
    fprintf(stderr,
            "swap-check: --old and --new name the same function ('%s')\n",
            old_name);
    return 1;
  }

  char why[512];
  why[0] = '\0';
  if (!swap_signatures_match(old_fn, new_fn, why, sizeof(why))) {
    fprintf(stderr, "swap-check: REFUSED - %s\n", why);
    fprintf(stderr,
            "  A swap has to keep the boundary it replaces. Change the "
            "signature and the callers change with it, which is a rebuild "
            "rather than a swap.\n");
    return 1;
  }

  IRVerifySnapshot *before = ir_verify_snapshot_capture(old_fn);
  if (!before) {
    fprintf(stderr, "swap-check: could not snapshot '%s'\n", old_name);
    return 1;
  }

  char divergence[512];
  char counterexample[512];
  char skip_reason[256];
  IRVerifyRewriteVerdict verdict = ir_verify_check_rewrite(
      ir_program, new_fn, before, divergence, sizeof(divergence),
      counterexample, sizeof(counterexample), skip_reason,
      sizeof(skip_reason));
  ir_verify_snapshot_free(before);

  switch (verdict) {
  case IR_VERIFY_REWRITE_VALIDATED:
    printf("swap-check: OK - '%s' matched '%s' on %d generated input sets\n",
           new_name, old_name, ir_verify_last_input_run_count());
    printf("  Inputs cover a fixed shape table plus the constants these two "
           "functions compare against, tested on both sides of each.\n");
    printf("  This is a differential test, not a proof: behavior on inputs "
           "outside those sets was not observed.\n");
    return 0;
  case IR_VERIFY_REWRITE_DIVERGED:
    fprintf(stderr, "swap-check: DIVERGED - '%s' does not match '%s'\n",
            new_name, old_name);
    fprintf(stderr, "  %s\n", divergence);
    if (counterexample[0]) {
      fprintf(stderr, "  %s\n", counterexample);
    }
    return 1;
  case IR_VERIFY_REWRITE_UNVERIFIABLE:
  default:
    fprintf(stderr,
            "swap-check: UNVERIFIABLE - the gate could not run '%s': %s\n",
            new_name, skip_reason[0] ? skip_reason : "unknown");
    return 2;
  }
}

IRFunction *ir_program_find_function(IRProgram *program, const char *name);

#define MACHINE_FUEL 20000000LL
#define MACHINE_STATE_WORDS 8
#define MACHINE_CODE_MAX 4096
#define MACHINE_STEP_MAX 1000000
#define MACHINE_LINE_MAX 256

static size_t machine_program_lines(ASTNode *program_node, const char **out,
                                    size_t capacity) {
  Program *program = program_node ? (Program *)program_node->data : NULL;
  size_t count = 0;
  for (size_t i = 0; program && i < program->declaration_count; i++) {
    ASTNode *declaration = program->declarations[i];
    VarDeclaration *variable = NULL;
    AggregateLiteral *rows = NULL;
    if (!declaration || declaration->type != AST_VAR_DECLARATION) {
      continue;
    }
    variable = (VarDeclaration *)declaration->data;
    if (!variable || !variable->name || strcmp(variable->name, "PROGRAM") != 0) {
      continue;
    }
    rows = variable->initializer &&
                   variable->initializer->type == AST_AGGREGATE_LITERAL
               ? (AggregateLiteral *)variable->initializer->data
               : NULL;
    if (!rows || rows->is_struct) {
      return 0;
    }
    for (size_t k = 0; k < rows->element_count && count < capacity; k++) {
      ASTNode *row = rows->elements[k];
      if (!row || row->type != AST_STRING_LITERAL || !row->data) {
        return 0;
      }
      out[count++] = ((StringLiteral *)row->data)->value;
    }
    return count;
  }
  return 0;
}

static size_t machine_drain_output(IRInterpMachine *interp, size_t from) {
  size_t count = ir_interp_extern_trace_count(interp);
  int wrote = 0;
  for (size_t i = from; i < count; i++) {
    const IRInterpExternCall *call = ir_interp_extern_trace(interp, i);
    size_t which = 0;
    if (!call) {
      continue;
    }
    if (strcmp(call->name, "write") == 0) {
      which = 1;
    } else if (strcmp(call->name, "fwrite") == 0 ||
               strcmp(call->name, "puts") == 0 ||
               strcmp(call->name, "fputs") == 0) {
      which = 0;
    } else {
      continue;
    }
    if (which < call->arg_count && call->arg_mem_len[which] > 0) {
      size_t length = call->arg_mem_len[which];
      if (strcmp(call->name, "write") == 0 && call->arg_count >= 3 &&
          call->args[2].i >= 0 && (size_t)call->args[2].i < length) {
        length = (size_t)call->args[2].i;
      }
      if (strcmp(call->name, "fwrite") == 0 && call->arg_count >= 3) {
        long long span = call->args[1].i * call->args[2].i;
        if (span >= 0 && (size_t)span < length) {
          length = (size_t)span;
        }
      }
      while (length > 0 && call->arg_mem[which][length - 1] == 0) {
        length--;
      }
      fwrite(call->arg_mem[which], 1, length, stdout);
      wrote = 1;
    }
  }
  if (wrote) {
    printf("\n");
  }
  return count;
}

static int machine_emulate(const MachineDesc *desc, ASTNode *program_node,
                           IRProgram *ir_program) {
  const char *lines[MACHINE_CODE_MAX];
  size_t starts[MACHINE_CODE_MAX];
  unsigned char code[MACHINE_CODE_MAX];
  unsigned char again[MACHINE_CODE_MAX];
  size_t line_count = machine_program_lines(program_node, lines,
                                            MACHINE_CODE_MAX);
  size_t length = 0;
  size_t steps = 0;
  size_t at = 0;
  size_t printed = 0;
  IRInterpMachine *interp = NULL;
  char error[256];
  if (line_count == 0) {
    fprintf(stderr,
            "error[N0002]: this file describes a machine and no program to "
            "run on it; a program is `const PROGRAM: string[N]`, one "
            "assembly line per row\n");
    return 1;
  }
  for (size_t i = 0; i < line_count; i++) {
    size_t written = 0;
    starts[i] = length;
    if (!machine_assemble(desc, lines[i], code + length,
                          MACHINE_CODE_MAX - length, &written, error,
                          sizeof(error))) {
      fprintf(stderr, "error[N0003]: line %zu of PROGRAM: %s\n", i + 1, error);
      return 1;
    }
    length += written;
  }

  {
    size_t cursor = 0;
    size_t out = 0;
    while (cursor < length) {
      const MachineInsn *insn = NULL;
      long long operands[MACHINE_OPERANDS];
      size_t consumed = 0;
      if (!machine_decode(desc, code, length, cursor, &insn, operands,
                          &consumed)) {
        fprintf(stderr,
                "error[N0004]: nothing in '%s' decodes the byte at offset "
                "%zu, so what it assembles is not what it can read back\n",
                desc->name, cursor);
        return 1;
      }
      for (size_t k = 0; k < insn->length; k++) {
        again[out + k] = insn->slot[k] >= 0
                             ? (unsigned char)operands[insn->slot[k]]
                             : insn->bytes[k];
      }
      out += insn->length;
      cursor += consumed;
    }
    if (out != length || memcmp(code, again, length) != 0) {
      fprintf(stderr,
              "error[N0004]: '%s' does not round-trip: what it assembled and "
              "what it decoded back are different bytes\n",
              desc->name);
      return 1;
    }
  }

  interp = ir_interp_create(ir_program);
  if (!interp) {
    fprintf(stderr, "error[N0005]: could not start the interpreter\n");
    return 1;
  }
  while (at < length) {
    const MachineInsn *insn = NULL;
    long long operands[MACHINE_OPERANDS];
    size_t consumed = 0;
    IRFunction *body = NULL;
    IRInterpValue args[MACHINE_OPERANDS];
    IRInterpValue answer;
    IRInterpStatus status;
    if (steps++ >= MACHINE_STEP_MAX) {
      fprintf(stderr,
              "error[N0006]: '%s' ran %d instructions without halting\n",
              desc->name, MACHINE_STEP_MAX);
      ir_interp_destroy(interp);
      return 1;
    }
    if (!machine_decode(desc, code, length, at, &insn, operands, &consumed)) {
      fprintf(stderr,
              "error[N0004]: nothing in '%s' decodes the byte at offset %zu\n",
              desc->name, at);
      ir_interp_destroy(interp);
      return 1;
    }
    body = ir_program_find_function(ir_program, insn->semantics);
    if (!body) {
      fprintf(stderr,
              "error[N0005]: '%s' says '%s' is what it does, and there is no "
              "such function to run\n",
              insn->name, insn->semantics);
      ir_interp_destroy(interp);
      return 1;
    }
    for (int k = 0; k < MACHINE_OPERANDS; k++) {
      memset(&args[k], 0, sizeof(args[k]));
      args[k].i = operands[k];
    }
    memset(&answer, 0, sizeof(answer));
    status = ir_interp_run(interp, body, args, MACHINE_OPERANDS, &answer,
                           MACHINE_FUEL);
    if (status != IR_INTERP_OK) {
      fprintf(stderr,
              "error[N0005]: '%s' at offset %zu did not finish; its semantics "
              "function trapped or ran out of steps\n",
              insn->name, at);
      ir_interp_destroy(interp);
      return 1;
    }
    printed = machine_drain_output(interp, printed);
    if (answer.i < 0) {
      at += consumed;
      continue;
    }
    if ((size_t)answer.i >= line_count) {
      break;
    }
    at = starts[answer.i];
  }
  {
    size_t globals = ir_interp_global_count(interp);
    for (size_t i = 0; i < globals; i++) {
      const char *name = ir_interp_global_name(interp, i);
      IRInterpValue value = ir_interp_global_value(interp, i);
      if (!name) {
        continue;
      }
      if (value.is_float) {
        printf("  %s = %f\n", name, value.f);
        continue;
      }
      {
        unsigned char words[MACHINE_STATE_WORDS * 8];
        long long read = ir_interp_read_bytes(
            interp, (unsigned long long)value.i, words, sizeof(words));
        if (read == (long long)sizeof(words)) {
          printf("  %s =", name);
          for (size_t k = 0; k < MACHINE_STATE_WORDS; k++) {
            long long word = 0;
            memcpy(&word, words + k * 8, 8);
            printf(" %lld", word);
          }
          printf("\n");
          continue;
        }
      }
      printf("  %s = %lld\n", name, value.i);
    }
  }
  ir_interp_destroy(interp);
  printf("%s: %zu instructions in %zu bytes, %zu executed\n", desc->name,
         line_count, length, steps);
  return 0;
}

static void live_record_global_layouts(const IRProgram *program) {
  const char **names = calloc(program->module_symbol_count + 1u,
                              sizeof(const char *));
  char **layouts = calloc(program->module_symbol_count + 1u, sizeof(char *));
  size_t count = 0;
  if (names && layouts) {
    for (size_t i = 0; i < program->module_symbol_count; i++) {
      const IRModuleSymbol *symbol = &program->module_symbols[i];
      if (symbol->kind != IR_MODSYM_VARIABLE || symbol->is_extern ||
          !symbol->type || !symbol->name) {
        continue;
      }
      layouts[count] = ir_lower_live_descriptor(symbol->type);
      if (layouts[count]) {
        names[count] = symbol->name;
        count++;
      }
    }
    live_set_global_layouts(names, (const char *const *)layouts, count);
  }
  for (size_t i = 0; layouts && i < count; i++) {
    free(layouts[i]);
  }
  free(names);
  free(layouts);
}

static int g_theorem_status = -1;

static int compile_memory_bounds_code(const char *code) {
  return strcmp(code, "M0105") == 0 || strcmp(code, "M0117") == 0;
}

static int compile_memory_reported(TypeChecker *checker,
                                   const IRBoundsFinding *finding) {
  ErrorReporter *reporter = checker ? checker->error_reporter : NULL;
  for (size_t i = 0; reporter && i < reporter->count; i++) {
    const ErrorReport *r = &reporter->errors[i];
    const char *file = r->span.filename;
    int same_file = !file || !finding->location.filename ||
                    strcmp(file, finding->location.filename) == 0;
    if (r->span.line == finding->location.line && r->code_override &&
        strncmp(r->code_override, "M01", 3) == 0 && same_file &&
        compile_memory_bounds_code(r->code_override) ==
            compile_memory_bounds_code(finding->code)) {
      return 1;
    }
    if (finding->note_location.line && r->code_override &&
        r->span.line == finding->note_location.line && same_file &&
        strcmp(r->code_override, finding->code) == 0) {
      return 1;
    }
  }
  return 0;
}

static void compile_report_bounds(void *context,
                                  const IRBoundsFinding *finding) {
  if (compile_memory_reported(context, finding)) {
    return;
  }
  type_checker_report_memory(context, finding->certain, finding->code,
                             finding->location,
                             finding->label ? finding->label : "out of bounds",
                             finding->note_location,
                             finding->note[0] ? finding->note : NULL,
                             finding->suggestion, finding->message);
}

static int g_compile_drop_proven_bounds = 0;
static int g_compile_explore = 0;
static int g_compile_search = 0;
static double g_memory_analysis_ms = 0.0;

static int compile_line_reported(ErrorReporter *reporter, SourceLocation at) {
  for (size_t i = 0; reporter && i < reporter->count; i++) {
    const ErrorReport *r = &reporter->errors[i];
    int same_file = !r->span.filename || !at.filename ||
                    strcmp(r->span.filename, at.filename) == 0;
    if (r->span.line == at.line && same_file && r->code_override &&
        strncmp(r->code_override, "M01", 3) == 0) {
      return 1;
    }
  }
  return 0;
}

static void compile_explore(TypeChecker *type_checker, IRProgram *program,
                            int systematic) {
  IRExploreFinding *found = NULL;
  size_t count =
      ir_explore_program(program, 3.0, systematic, &found);
  for (size_t i = 0; i < count; i++) {
    const IRExploreFinding *f = &found[i];
    if (compile_line_reported(type_checker->error_reporter, f->location)) {
      continue;
    }
    char message[640];
    snprintf(message, sizeof(message),
             "This line %s when `main` %s on the input `%s`", f->message,
             f->leak ? "returns" : "runs", f->input);
    SourceLocation none;
    memset(&none, 0, sizeof(none));
    type_checker_report_memory(
        type_checker, !f->leak, "M0140", f->location,
        f->leak ? "never freed on this input" : "fails on this input", none,
        NULL,
        f->leak ? "Free the block on every path that leaves it behind"
                : "Run the program on this input to see the fault, then guard "
                  "the access",
        message);
  }
  free(found);
}

static int compile_check_bounds(TypeChecker *type_checker,
                                IRProgram *program) {
  int errors = 0;
  IRBoundsProofs proofs;
  memset(&proofs, 0, sizeof(proofs));
  IRBoundsProofs *use = g_compile_drop_proven_bounds ? &proofs : NULL;
  ErrorReporter *reporter = type_checker ? type_checker->error_reporter : NULL;
  if (program && reporter) {
    int before = error_reporter_get_error_count(reporter);
    ir_bounds_check(program, compile_report_bounds, type_checker, use);
    if (g_compile_explore || g_compile_search) {
      compile_explore(type_checker, program, !g_compile_explore);
    }
    errors = error_reporter_get_error_count(reporter) > before;
  }
  ir_bounds_strip(program, use);
  if (use && mettle_env_flag("METTLE_BOUNDS_PROOFS")) {
    fprintf(stderr,
            "bounds checks: %zu indexed accesses, %zu proven safe, %zu "
            "checks removed, %zu by every caller; unproven: %zu unseen, %zu "
            "no extent, %zu not asked, %zu sampled, %zu refuted, %zu "
            "undecided, %zu repeated; %zu loops versioned\n",
            proofs.checks, proofs.why[1], proofs.removed,
            proofs.removed_by_callers, proofs.why[0],
            proofs.why[2], proofs.why[3], proofs.why[4], proofs.why[5],
            proofs.why[6], proofs.why[7], proofs.versioned);
  }
  ir_bounds_proofs_free(&proofs);
  return !errors;
}

static int compile_lower_to_ir(ASTNode *program, TypeChecker *type_checker,
                               SymbolTable *symbol_table,
                               int emit_runtime_checks, int emit_safety_checks,
                               int check_bounds, IRProgram **out_ir_program,
                               char **out_ir_error) {
  int errors_before_lowering =
      type_checker && type_checker->error_reporter
          ? error_reporter_get_error_count(type_checker->error_reporter)
          : 0;
  ir_lowering_set_bounds_markers(check_bounds);
  *out_ir_program =
      ir_lower_program(program, type_checker, symbol_table, out_ir_error,
                       emit_runtime_checks, emit_safety_checks);
  ir_lowering_set_bounds_markers(0);
  if (type_checker && type_checker->error_reporter &&
      error_reporter_get_error_count(type_checker->error_reporter) >
          errors_before_lowering) {
    error_reporter_print_errors(type_checker->error_reporter);
    return 0;
  }
  double analysis_started = compiler_profile_now_ms();
  int bounds_ok =
      !check_bounds || compile_check_bounds(type_checker, *out_ir_program);
  g_memory_analysis_ms += compiler_profile_now_ms() - analysis_started;
  if (!bounds_ok) {
    error_reporter_print_errors(type_checker->error_reporter);
    return 0;
  }
  int has_proofs = *out_ir_program && ir_program_has_theorems(*out_ir_program);
  if (*out_ir_program && (has_proofs || ir_theorem_stop_after())) {
    int proved = ir_theorems_check(*out_ir_program);
    if (ir_theorem_stop_after()) {
      if (!has_proofs) {
        printf("no theorems or prove calls in this program\n");
      }
      g_theorem_status = proved ? 0 : 1;
      return 0;
    }
    if (!proved) {
      return 0;
    }
  }
  if (*out_ir_program) {
    const char *const *type_names = NULL;
    const char *const *type_layouts = NULL;
    size_t type_count = ir_lower_live_type_layouts(&type_names, &type_layouts);
    live_record_global_layouts(*out_ir_program);
    live_set_type_layouts(type_names, type_layouts, type_count);
  }
  if (!*out_ir_program) {
    if (type_checker && type_checker->error_reporter &&
        error_reporter_has_errors(type_checker->error_reporter)) {
      error_reporter_print_errors(type_checker->error_reporter);
      return 0;
    }
    mettle_compiler_ice_report("IR lowering failed",
                               *out_ir_error ? *out_ir_error : NULL);
    return 0;
  }
  return 1;
}

#include "ir/ml_opt.h"

static IRGlobalIntConst *collect_global_int_consts(ASTNode *program,
                                                   size_t *out_count) {
  *out_count = 0;
  if (!program || program->type != AST_PROGRAM || !program->data) {
    return NULL;
  }
  Program *prog = (Program *)program->data;
  IRGlobalIntConst *consts = NULL;
  size_t count = 0, capacity = 0;
  for (size_t i = 0; i < prog->declaration_count; i++) {
    ASTNode *decl = prog->declarations[i];
    if (!decl || decl->type != AST_VAR_DECLARATION || !decl->data) {
      continue;
    }
    VarDeclaration *vd = (VarDeclaration *)decl->data;
    if (!vd->name || !vd->type_name || vd->is_extern || vd->is_exported ||
        vd->link_name || !vd->initializer) {
      continue;
    }
    if (strcmp(vd->type_name, "int8") != 0 &&
        strcmp(vd->type_name, "int16") != 0 &&
        strcmp(vd->type_name, "int32") != 0 &&
        strcmp(vd->type_name, "int64") != 0 &&
        strcmp(vd->type_name, "uint8") != 0 &&
        strcmp(vd->type_name, "uint16") != 0 &&
        strcmp(vd->type_name, "uint32") != 0 &&
        strcmp(vd->type_name, "uint64") != 0) {
      continue;
    }
    ASTNode *init = vd->initializer;
    long long sign = 1;
    if (init->type == AST_UNARY_EXPRESSION && init->data) {
      UnaryExpression *ue = (UnaryExpression *)init->data;
      if (!ue->operator|| strcmp(ue->operator, "-") != 0 || !ue->operand) {
        continue;
      }
      sign = -1;
      init = ue->operand;
    }
    if (init->type != AST_NUMBER_LITERAL || !init->data) {
      continue;
    }
    NumberLiteral *nl = (NumberLiteral *)init->data;
    if (nl->is_float) {
      continue;
    }
    if (count >= capacity) {
      size_t nc = capacity ? capacity * 2 : 16;
      IRGlobalIntConst *grown =
          (IRGlobalIntConst *)realloc(consts, nc * sizeof(*grown));
      if (!grown) {
        free(consts);
        return NULL;
      }
      consts = grown;
      capacity = nc;
    }
    consts[count].name = vd->name;
    consts[count].value = sign * nl->int_value;
    count++;
  }
  *out_count = count;
  return consts;
}

static int compile_targets_arm64_object(const CompilerOptions *options) {
  if (options && options->emit_arm64_obj) {
    return 1;
  }
  return mtlc_target()->arch == MTLC_TARGET_ARCH_AARCH64 &&
         !(options && options->emit_arm64);
}

static int compile_isa_has_vector(const CompilerOptions *options);
static int compile_targets_riscv(void);

static RiscvVectorGate compile_vector_gate(const CompilerOptions *options) {
  if (!compile_targets_riscv() || !compile_isa_has_vector(options)) {
    return NULL;
  }
  return riscv_vector_gate(mtlc_target()->code_bits);
}

static int compile_targets_riscv(void) {
  return mtlc_target()->arch == MTLC_TARGET_ARCH_RISCV64 ||
         mtlc_target()->arch == MTLC_TARGET_ARCH_RISCV32;
}

static int compile_lowers_ir_directly(const CompilerOptions *options) {
  return compile_targets_arm64_object(options) || compile_targets_riscv();
}

static int compile_compact_target(const CompilerOptions *options) {
  int objective = rm_objective_from_name(options->objective);
  if (!compile_targets_riscv() || objective == RM_OBJECTIVE_SPEED) {
    return 0;
  }
  return objective == RM_OBJECTIVE_SIZE ? 2 : 1;
}

static int compile_inline_alternatives(int compact_target) {
  return compact_target == 1 && !mtlc_target_is_riscv_linux(mtlc_target());
}

static void compile_publish_optimizer_costs(void) {
  const MtlcTargetDescription *machine = mtlc_target_current_description();
  IROptCost cost;
  if (!machine) {
    ir_opt_cost_reset();
    return;
  }
  cost.op = machine->cost_op;
  cost.load = machine->cost_load;
  cost.store = machine->cost_store;
  cost.branch = machine->cost_branch;
  cost.multiply = machine->cost_multiply;
  cost.multiply_float = machine->cost_multiply_float;
  cost.divide = machine->cost_divide;
  cost.divide_float = machine->cost_divide_float;
  cost.call = machine->cost_call;
  cost.allocate = machine->cost_allocate;
  cost.vector_width = machine->vector_width;
  cost.subgroup_width = machine->subgroup_width;
  ir_opt_cost_describe(&cost);
}

static int compile_check_numerics(IRProgram *ir_program,
                                  const CompilerOptions *options) {
  IRNumericsFailure failure;
  char *report = NULL;
  if (options->test_mode || !ir_numerics_program_has_contracts(ir_program)) {
    return 1;
  }
  if (!ir_numerics_check(ir_program, &failure, &report)) {
    fprintf(stderr, "error[%s]: %s\n  --> %s\n", failure.code,
            failure.message,
            options->input_filename ? options->input_filename : "?");
    free(report);
    return 0;
  }
  if (report && (options->explain || options->report_gpu_types)) {
    fputs(report, stderr);
  }
  free(report);
  ir_program_drop_numerics_harnesses(ir_program);
  return 1;
}

static void compile_explain_target(const CompilerOptions *options) {
  ir_explain_set_target_name(options->emit_metal   ? "metal"
                             : options->emit_ptx   ? "ptx"
                             : options->emit_spirv ? "spirv"
                                                   : mtlc_target()->triple);
  if (options->explain_fragment) {
    ir_explain_set_fragment(options->explain_fragment, "kernels");
  }
}

static void compile_stage_verification(const CompilerOptions *options) {
  if (options->verify_stages && !options->no_verify && !ir_verify_enabled() &&
      !mettle_trust_mode_active(NULL)) {
    ir_verify_set_default(1);
  }
}

static void compile_report_ml_opt_refusal(const CompilerOptions *options) {
  if (compile_targets_riscv()) {
    fprintf(stderr,
            "Error: --ml-opt is not supported on the %s target; it runs only "
            "where the x86-64 backend compiles the program\n",
            mtlc_target()->triple);
    return;
  }
  fprintf(stderr,
          "Error: --ml-opt is not target-neutral and cannot be combined "
          "with --emit-arm64, --emit-arm64-obj, --emit-ptx, "
          "--emit-spirv, or --emit-metal%s\n",
          compile_targets_arm64_object(options) && !options->emit_arm64_obj
              ? " (this host emits AArch64 objects)"
              : "");
}

static void compile_riscv_ir_gates(IROptimizeOptions *ir_optimize_options,
                                   const CompilerOptions *options) {
  ir_optimize_options->vector_kernel_ok = compile_vector_gate(options);
  ir_optimize_options->self_inline_ok =
      compile_targets_riscv()
          ? riscv_self_inline_gate(mtlc_target()->code_bits)
          : NULL;
  ir_optimize_options->vector_kernel_why =
      ir_optimize_options->vector_kernel_ok ? riscv_vector_why : NULL;
  ir_optimize_options->constant_locals = compile_targets_riscv();
  ir_optimize_options->unwritten_globals =
      compile_targets_riscv() && !options->riscv_library &&
      (options->flat_output || options->elf_output);
  ir_optimize_options->sole_calls = ir_optimize_options->unwritten_globals;
  ir_optimize_options->nonzero_pointers = compile_targets_riscv();
}

static int compile_records_inline_sites(const CompilerOptions *options) {
  int riscv = mtlc_target()->arch == MTLC_TARGET_ARCH_RISCV64 ||
              mtlc_target()->arch == MTLC_TARGET_ARCH_RISCV32;
  return riscv && (options->debug_mode || options->generate_debug_symbols ||
                   options->generate_line_mapping);
}

static int compile_optimize_ir(IRProgram *ir_program, ASTNode *ast_program,
                               const CompilerOptions *options) {
  IROptimizeOptions ir_optimize_options = {0};
  compile_publish_optimizer_costs();
  compile_stage_verification(options);
  ir_inline_sites_enable(compile_records_inline_sites(options));
  int target_neutral = options->emit_arm64 || options->emit_ptx ||
                       options->emit_spirv || options->emit_metal ||
                       compile_lowers_ir_directly(options);
  if (options->ml_opt && target_neutral) {
    compile_report_ml_opt_refusal(options);
    return 0;
  }
  ir_optimize_options.preserve_function_boundaries =
      options->profile_runtime ? 1 : 0;
  ir_optimize_options.simd_report = options->simd_report;
  ir_optimize_options.explain = options->explain;
  ir_optimize_options.explain_focus_file =
      options->explain_all ? NULL : options->input_filename;
  ir_explain_set_output_path(options->output_filename);
  ir_explain_set_json(options->explain_json ? 1 : 0);
  ir_explain_set_text(options->explain_view ? 0 : 1);
  compile_explain_target(options);
  {
    static char *source_path = NULL;
    free(source_path);
    source_path = options->input_filename
                      ? mettle_realpath(options->input_filename, NULL)
                      : NULL;
    ir_explain_set_source_path(source_path);
  }
  ir_explain_set_filter(options->explain_filter);
  if (options->explain_json && !options->annotate_asm) {
    mir_annotate_set_enabled(1);
    mir_annotate_set_cost_only(1);
    mir_annotate_set_output_path(options->output_filename);
    mir_annotate_set_source_file(options->input_filename);
  }
  if (options->explain_json) {
    ir_explain_set_retain_remarks(1);
  }
  if (options->annotate_asm) {
    mir_annotate_set_enabled(1);
    mir_annotate_set_syntax((MirAnnotSyntax)options->asm_syntax);
    mir_annotate_set_output_path(options->output_filename);
    mir_annotate_set_source_file(options->input_filename);
    if (options->annotate_q_lo)
      mir_annotate_set_line_query(options->annotate_q_lo, options->annotate_q_hi,
                                  options->annotate_q_fn);
    else if (options->annotate_q_fn)
      mir_annotate_set_line_query(0, 0, options->annotate_q_fn);
    if (options->annotate_hot) mir_annotate_set_hot_query(options->annotate_hot);
    riscv_annotate_configure(1, options->output_filename,
                             options->flat_output,
                             options->input_filename, options->annotate_q_lo,
                             options->annotate_q_hi, options->annotate_q_fn,
                             options->annotate_hot);
    ir_explain_set_retain_remarks(1);
  }
  size_t global_const_count = 0;
  IRGlobalIntConst *global_consts =
      options->live ? NULL
                    : collect_global_int_consts(ast_program, &global_const_count);
  ir_optimize_options.global_int_consts = global_consts;
  ir_optimize_options.global_int_const_count = global_const_count;
  ir_optimize_options.whole_program = options->building_executable;
  ir_optimize_options.gpu_device_only =
      options->emit_ptx || options->emit_spirv || options->emit_metal;
  ir_optimize_options.scalar_target =
      !ir_optimize_options.gpu_device_only &&
      (options->emit_arm64 || compile_lowers_ir_directly(options));
  ir_optimize_options.target_neutral_only =
      target_neutral && !ir_optimize_options.scalar_target;
  compile_riscv_ir_gates(&ir_optimize_options, options);
  ir_optimize_options.compact_target = compile_compact_target(options);
  ir_optimize_options.threaded_loops =
      ir_optimize_options.scalar_target &&
      mtlc_target_is_riscv_linux(mtlc_target());
  ir_optimize_options.inline_alternatives =
      compile_inline_alternatives(ir_optimize_options.compact_target);
  if (options->emit_arm64) {
    for (size_t i = 0; i < ir_program->function_count; i++) {
      IRFunction *function = ir_program->functions[i];
      if (function && arm64_ir_function_is_intercepted(function->name)) {
        function->is_noinline = 1;
      }
    }
  }
  int opt_ok = ir_optimize_program(ir_program, &ir_optimize_options);
  free(global_consts);
  if (opt_ok) {
    ir_program_drop_rewrite_rules(ir_program);
  }
  if (opt_ok && options->safe && !options->emit_ptx && !options->emit_spirv &&
      !options->emit_metal && !ir_safety_retire_dangling_notes(ir_program)) {
    mettle_compiler_ice_report("Failed to retire --safe stack notes", NULL);
    return 0;
  }
  if (!opt_ok) {
    if (!ir_optimize_had_user_error()) {
      mettle_compiler_ice_report("IR optimization failed", NULL);
    }
    return 0;
  }
  if (!compile_check_numerics(ir_program, options)) {
    return 0;
  }
  if (options->ml_opt) {
    MLOptStats ml = {0};
    ir_apply_ml_opt(ir_program, &ml);
    int hoisted = ir_hoist_constants(ir_program);
    fprintf(stderr, "--ml-opt: %d model proposal%s", ml.proposals,
            ml.proposals == 1 ? "" : "s");
    if (ml.proposals > 0) {
      fprintf(stderr, ": %d applied (%d validated equivalent, %d proven-only)",
              ml.validated + ml.proven, ml.validated, ml.proven);
      if (ml.rejected > 0) {
        fprintf(stderr, ", %d REJECTED by the validator", ml.rejected);
      }
      if (ml.skipped > 0) {
        fprintf(stderr, ", %d skipped", ml.skipped);
      }
    }
    fprintf(stderr, "; hoisted %d large constants\n", hoisted);
    if (options->explain) {
      ir_explain_ml_opt("_mlopt.explain");
    }
  }
  return 1;
}

static int compile_generate_code(CodeGenerator *code_generator) {
  if (!code_generator_generate_program(code_generator)) {
    const char *message = (code_generator && code_generator->error_message)
                              ? code_generator->error_message
                              : "Unknown error";
    if (code_generator && code_generator->has_user_error) {
      fprintf(stderr, "error: %s\n", message);
      return 0;
    }
    fprintf(stderr, "Code generation error: %s\n", message);
    mettle_compiler_ice_report("Code generation failed",
                               code_generator && code_generator->error_message
                                   ? code_generator->error_message
                                   : NULL);
    return 0;
  }
  return 1;
}

static void compile_dump_device_ir(IRProgram *program,
                                   const char *output_filename) {
  char *ir_output = build_sidecar_filename(output_filename, ".ir");
  if (!ir_output) {
    fprintf(stderr,
            "Warning: Failed to allocate IR output filename for '%s'\n",
            output_filename ? output_filename : "<device module>");
    return;
  }
  FILE *ir_file = fopen(ir_output, "w");
  if (!ir_file) {
    fprintf(stderr, "Warning: Could not create IR file '%s': %s\n",
            ir_output, strerror(errno));
  } else {
    if (!ir_program_dump(program, ir_file)) {
      fprintf(stderr, "Warning: Failed to write IR dump to '%s'\n",
              ir_output);
    }
    fclose(ir_file);
  }
  free(ir_output);
}

static void compile_dump_ast(ASTNode *program, const char *output_filename) {
  char *ast_output = build_sidecar_filename(output_filename, ".ast");
  if (!ast_output) {
    fprintf(stderr,
            "Warning: Failed to allocate AST output filename for '%s'\n",
            output_filename ? output_filename : "<output>");
    return;
  }
  FILE *ast_file = fopen(ast_output, "w");
  if (!ast_file) {
    fprintf(stderr, "Warning: Could not create AST file '%s': %s\n",
            ast_output, strerror(errno));
  } else {
    int ast_ok = ast_dump_program(ast_file, program);
    if (fclose(ast_file) != 0) {
      ast_ok = 0;
    }
    if (!ast_ok) {
      fprintf(stderr, "Warning: Failed to write AST dump to '%s'\n",
              ast_output);
    }
  }
  free(ast_output);
}

typedef struct {
  IRProgram *program;
  TypeChecker *type_checker;
  ErrorReporter *reporter;
  const char *filename;
  FILE *report;
  long long budget;
} TraceRuleContext;

static int trace_line_load(char *line) {
  char *field[6];
  size_t count = 0;
  char *at = line;
  while (count < 6) {
    field[count++] = at;
    at = strchr(at, '|');
    if (!at) {
      break;
    }
    *at++ = '\0';
  }
  if (count != 6) {
    return 0;
  }
  ir_trace_record(field[0], field[1], field[2][0] ? field[2] : NULL,
                  (size_t)strtoull(field[3], NULL, 10),
                  (size_t)strtoull(field[4], NULL, 10),
                  strtoll(field[5], NULL, 10));
  return 1;
}

static int trace_file_load(const char *path, size_t *out_events,
                           size_t *out_dropped) {
  char *text = read_file(path);
  char *at = text;
  size_t events = 0;
  size_t dropped = 0;
  if (!text) {
    fprintf(stderr, "Error: could not read the recorded trace '%s'\n", path);
    return 0;
  }
  ir_trace_set_collect(1);
  ir_trace_begin(path);
  while (at && *at) {
    char *end = strchr(at, '\n');
    if (end) {
      *end = '\0';
    }
    while (*at == '\r') {
      at++;
    }
    {
      size_t length = strlen(at);
      while (length > 0 && (at[length - 1] == '\r' || at[length - 1] == ' ')) {
        at[--length] = '\0';
      }
    }
    if (*at) {
      if (strncmp(at, "dropped|", 8) == 0) {
        dropped++;
      }
      if (!trace_line_load(at)) {
        fprintf(stderr,
                "Error: '%s' is not a recorded trace: a line is not "
                "kind|name|file|line|column|value\n",
                path);
        free(text);
        return 0;
      }
      events++;
    }
    at = end ? end + 1 : NULL;
  }
  free(text);
  if (out_events) {
    *out_events = events;
  }
  if (out_dropped) {
    *out_dropped = dropped;
  }
  return 1;
}

static int compile_run_trace_rules(void *raw, const char *test_name) {
  TraceRuleContext *ctx = (TraceRuleContext *)raw;
  IRRuleImage image;
  IRRuleStats stats;
  char *error = NULL;
  int ok;
  (void)test_name;
  if (!ctx || !ir_program_has_rules_of(ctx->program, IR_RULE_OVER_TRACE)) {
    return 1;
  }
  if (!rule_reflect_build_trace(ctx->type_checker, ctx->filename, &image,
                                &error)) {
    fprintf(stderr, "Error: %s\n",
            error ? error : "could not reflect the trace");
    free(error);
    return 0;
  }
  ok = ir_rules_run_kind(ctx->program, &image, ctx->reporter, ctx->report,
                         ctx->budget, 0, IR_RULE_OVER_TRACE, &stats);
  ir_rule_image_free(&image);
  if (!ok) {
    error_reporter_print_errors(ctx->reporter);
  }
  return ok;
}

static TraceRuleContext g_trace_rule_context;

static int compile_run_comptime(IRProgram *ir_program, ASTNode *program,
                                const CompilerOptions *options,
                                ErrorReporter *error_reporter,
                                const char *input_filename,
                                const char *source) {
  if (options->optimize && !compile_optimize_ir(ir_program, program, options)) {
    return 1;
  }
  ir_program_drop_rewrite_rules(ir_program);
  ir_interp_set_purity_fault(options->check_purity_fault);
  if (options->test_mode) {
    int status;
    if (ir_program_has_rules_of(ir_program, IR_RULE_OVER_TRACE)) {
      ir_trace_set_collect(1);
      g_trace_rule_context.program = ir_program;
      g_trace_rule_context.type_checker = (TypeChecker *)options->trace_rule_checker;
      g_trace_rule_context.reporter = error_reporter;
      g_trace_rule_context.filename = input_filename;
      g_trace_rule_context.report = options->report_rules ? stdout : NULL;
      g_trace_rule_context.budget =
          options->rule_budget_set ? options->rule_budget : 0;
      ir_comptime_set_trace_rules(compile_run_trace_rules,
                                  &g_trace_rule_context);
    }
    status = ir_comptime_run_tests(ir_program, error_reporter, input_filename,
                                   options->test_filter);
    ir_comptime_set_trace_rules(NULL, NULL);
    ir_trace_set_collect(0);
    ir_trace_reset();
    return status;
  }
  return ir_comptime_trace(ir_program, error_reporter, input_filename, source,
                           options->trace_function, options->trace_args,
                           options->trace_arg_count);
}

static int compile_optimize_device_ir(IRProgram *ir_program, ASTNode *program,
                                      const CompilerOptions *options,
                                      CompilerProfile *profile) {
  double phase_start;
  int opt_ok;
  if (!options->optimize && !program_holds_tile_kernels(ir_program)) {
    return compile_check_numerics(ir_program, options);
  }
  compiler_set_phase(PROFILE_PHASE_IR_OPTIMIZATION);
  phase_start = compiler_profile_begin(profile);
  opt_ok = compile_optimize_ir(ir_program, program, options);
  compiler_profile_add(profile, PROFILE_PHASE_IR_OPTIMIZATION, phase_start);
  return opt_ok;
}

static int compile_write_kernel_declarations(ASTNode *program,
                                             const CompilerOptions *options,
                                             const char *input_filename,
                                             const char *output_filename) {
  char decls_path[1024];
  if (!options->emit_kernel_decls) {
    return 1;
  }
  if (options->emit_kernel_decls[0]) {
    snprintf(decls_path, sizeof(decls_path), "%s", options->emit_kernel_decls);
  } else {
    snprintf(decls_path, sizeof(decls_path), "%s.mettle", output_filename);
  }
  return write_kernel_declarations(program, decls_path, input_filename);
}

static int compile_fragment_failure(const CompilerOptions *options,
                                    const char *message) {
  char path[4200];
  FILE *out = NULL;
  if (!options->device_report_only || !options->explain_fragment) {
    return 0;
  }
  snprintf(path, sizeof(path), "%s.err", options->explain_fragment);
  out = fopen(path, "w");
  if (!out) {
    return 0;
  }
  fprintf(out, "error: %s\n", message ? message : "unknown");
  fclose(out);
  return 1;
}

static int compile_emit_ptx(IRProgram *ir_program, ASTNode *program,
                            CodeGenerator *code_generator,
                            const CompilerOptions *options,
                            const char *input_filename,
                            const char *output_filename,
                            CompilerProfile *profile) {
  FILE *ptx_out;
  char *ptx_err = NULL;
  PtxEmitOptions ptx_options = {options->ptx_target, options->ptx_isa_major,
                                options->ptx_isa_minor,
                                options->ptx_tensor_tuple_budget,
                                options->gpu_checks,
                                options->report_gpu_types,
                                options->gpu_no_line_tables,
                                options->gpu_tier};
  int ok;

  if (!ir_program_bind_device_asm(ir_program, &ptx_err)) {
    fprintf(stderr, "Error: PTX emission failed: %s\n",
            ptx_err ? ptx_err : "unknown");
    free(ptx_err);
    return 1;
  }
  if (!compile_optimize_device_ir(ir_program, program, options, profile)) {
    return 1;
  }
  if (options->dump_ir) {
    compile_dump_device_ir(ir_program, output_filename);
  }
  ptx_out = fopen(output_filename, "w");
  if (!ptx_out) {
    fprintf(stderr, "Error: could not open PTX output '%s'\n", output_filename);
    return 1;
  }
  ok = ptx_emit_program(ir_program, code_generator, ptx_out, &ptx_options,
                        &ptx_err);
  fclose(ptx_out);
  if (!ok && compile_fragment_failure(options, ptx_err)) {
    free(ptx_err);
    return 1;
  }
  if (!ok) {
    if (ptx_err && strlen(ptx_err) > 7 && ptx_err[0] >= 'A' &&
        ptx_err[0] <= 'Z' && ptx_err[5] == ':' && ptx_err[6] == ' ') {
      fprintf(stderr, "error[%.5s]: %s\n  --> %s\n", ptx_err, ptx_err + 7,
              input_filename ? input_filename : "?");
    } else {
      fprintf(stderr, "Error: PTX emission failed: %s\n",
              ptx_err ? ptx_err : "unknown");
    }
    free(ptx_err);
    return 1;
  }
  if (options->explain && options->optimize) {
    explain_ptx_measures(ir_program, output_filename, options->ptx_target);
    ir_explain_target_flush("PTX");
  }
  if (!confirm_tile_residency(ir_program, output_filename, options->ptx_target,
                              input_filename)) {
    remove(output_filename);
    return 1;
  }
  if (options->gpu_tier &&
      !confirm_tier_assembles(output_filename, options->ptx_target,
                              input_filename)) {
    remove(output_filename);
    return 1;
  }
  if (options->report_gpu_types && !options->explain &&
      ptx_tile_report_text()[0]) {
    printf("register tiles\n%s\n", ptx_tile_report_text());
  }
  if (!options->device_image) {
    printf("Generated PTX: %s\n", output_filename);
  }
  if (!compile_write_kernel_declarations(program, options, input_filename,
                                         output_filename)) {
    return 1;
  }
  if (options->report_occupancy) {
    int sm_count = options->report_sms;
    int sm_count_is_local = 0;
    if (sm_count <= 0) {
      sm_count = detect_gpu_sm_count();
      sm_count_is_local = sm_count > 0;
    }
    report_ptx_occupancy(ir_program, output_filename, options->ptx_target,
                         sm_count, sm_count_is_local);
  }
  return 0;
}

static int compile_emit_spirv(IRProgram *ir_program, ASTNode *program,
                              CodeGenerator *code_generator,
                              const CompilerOptions *options,
                              const char *output_filename,
                              CompilerProfile *profile) {
  FILE *spv_out;
  char *spv_err = NULL;
  int ok;

  if (!compile_optimize_device_ir(ir_program, program, options, profile)) {
    return 1;
  }
  if (options->dump_ir) {
    compile_dump_device_ir(ir_program, output_filename);
  }
  spv_out = fopen(output_filename, "wb");
  if (!spv_out) {
    fprintf(stderr, "Error: could not open SPIR-V output '%s'\n",
            output_filename);
    return 1;
  }
  ok = spirv_emit_program(ir_program, code_generator, spv_out, &spv_err);
  fclose(spv_out);
  if (!ok) {
    fprintf(stderr, "Error: SPIR-V emission failed: %s\n",
            spv_err ? spv_err : "unknown");
    free(spv_err);
    return 1;
  }
  if (options->explain && options->optimize) {
    ir_explain_target_flush("SPIR-V");
  }
  printf("Generated SPIR-V: %s\n", output_filename);
  return 0;
}

static int compile_emit_metal(IRProgram *ir_program, ASTNode *program,
                              const CompilerOptions *options,
                              const char *input_filename,
                              const char *output_filename,
                              CompilerProfile *profile) {
  FILE *metal_out;
  char *metal_err = NULL;
  MslEmitOptions metal_options;
  int ok;

  msl_emit_default_options(&metal_options);
  if (options->metal_version_major) {
    metal_options.version_major = options->metal_version_major;
    metal_options.version_minor = options->metal_version_minor;
  }
  metal_options.fast_math = options->metal_fast_math;
  metal_options.gpu_checks = options->gpu_checks;
  if (!compile_optimize_device_ir(ir_program, program, options, profile)) {
    return 1;
  }
  if (options->dump_ir) {
    compile_dump_device_ir(ir_program, output_filename);
  }
  metal_out = fopen(output_filename, "w");
  if (!metal_out) {
    fprintf(stderr, "Error: could not open Metal output '%s'\n",
            output_filename);
    return 1;
  }
  ok = msl_emit_program(ir_program, metal_out, &metal_options, &metal_err);
  fclose(metal_out);
  if (!ok && compile_fragment_failure(options, metal_err)) {
    free(metal_err);
    remove(output_filename);
    return 1;
  }
  if (!ok) {
    fprintf(stderr, "Error: Metal emission failed: %s\n  --> %s\n",
            metal_err ? metal_err : "unknown",
            input_filename ? input_filename : "?");
    free(metal_err);
    remove(output_filename);
    return 1;
  }
  if (options->explain && options->optimize) {
    ir_explain_target_flush("Metal");
  }
  if (!options->device_image) {
    printf("Generated Metal: %s\n", output_filename);
  }
  if (!compile_write_kernel_declarations(program, options, input_filename,
                                         output_filename)) {
    return 1;
  }
  return 0;
}

static int compile_emit_arm64(IRProgram *ir_program, ASTNode *program,
                              const CompilerOptions *options,
                              const char *output_filename) {
  Arm64Emit ae;
  unsigned char *arm64_data = NULL;
  size_t arm64_data_len = 0;
  int ok;

  if (options->optimize && !compile_optimize_ir(ir_program, program, options)) {
    return 1;
  }
  ir_program_drop_rewrite_rules(ir_program);
  arm64_emit_init(&ae);
  ok = arm64_ir_encode_program(&ae, ir_program, "main", &arm64_data,
                               &arm64_data_len) &&
       arm64_emit_finalize(&ae);
  if (options->explain && options->optimize) {
    ir_explain_backend_flush();
  }
  if (ok) {
    ok = arm64_write_elf(output_filename, ae.code.data, ae.code.len,
                         arm64_data, arm64_data_len);
    if (!ok) {
      fprintf(stderr,
              "Error: could not write AArch64 ELF '%s' (I/O failure, or the "
              "program's %zu bytes of code reach the fixed address of the "
              "writable segment; use the object path for a program this "
              "large)\n",
              output_filename, ae.code.len);
    }
  } else {
    fprintf(stderr, "Error: AArch64 lowering failed: %s\n",
            arm64_error_reason(&ae));
  }
  free(arm64_data);
  arm64_emit_free(&ae);
  if (!ok) {
    return 1;
  }
  printf("Generated AArch64 ELF: %s\n", output_filename);
  return 0;
}

static int compile_wants_debug_info(const CompilerOptions *options) {
  return options->debug_mode || options->generate_debug_symbols ||
         options->generate_line_mapping ||
         options->generate_stack_trace_support ||
         (options->generate_crash_report && options->building_executable);
}

static int compile_wants_debug_sidecar(const CompilerOptions *options) {
  return options->debug_mode || options->generate_debug_symbols ||
         options->generate_line_mapping
             ? 1
             : 0;
}

static int compile_targets_bare_runtime(void) {
  return compile_targets_riscv() &&
         mtlc_target()->os == MTLC_TARGET_OS_NONE;
}

static int compile_isa_has_e(const CompilerOptions *options) {
  RiscvIsa isa;
  return options->isa && riscv_isa_parse(options->isa, &isa) &&
         (isa.extensions & RISCV_EXT_E) != 0;
}

static int compile_isa_has_f(const CompilerOptions *options) {
  RiscvIsa isa;
  return options->isa && riscv_isa_parse(options->isa, &isa) &&
         (isa.extensions & RISCV_EXT_F) != 0;
}

static const char *compile_linux_jmp(const CompilerOptions *options) {
  RiscvIsa isa;
  if (!options->isa || !riscv_isa_parse(options->isa, &isa) ||
      (isa.extensions & RISCV_EXT_F) == 0) {
    return "std/rt/linux_jmp";
  }
  return (isa.extensions & RISCV_EXT_D) != 0 ? "std/rt/linux_jmpd"
                                             : "std/rt/linux_jmpf";
}

static int compile_isa_has_vector(const CompilerOptions *options) {
  RiscvIsa isa;
  return options->isa && riscv_isa_parse(options->isa, &isa) &&
         (isa.extensions & RISCV_EXT_ZVE32X) != 0;
}

static int compile_board_path(const CompilerOptions *options, char *path,
                              size_t capacity);
static int compile_parse_board(const char *path, MtlcBoardDescription *board);

static int compile_board_supervisor(const CompilerOptions *options) {
  MtlcBoardDescription board;
  char path[1024];
  return options->board && compile_board_path(options, path, sizeof(path)) &&
         compile_parse_board(path, &board) &&
         board_desc_is_supervisor(&board);
}

static const char *compile_bare_start_one_hart(const CompilerOptions *options,
                                               int rv32e, int vector) {
  if (compile_isa_has_f(options) && !rv32e) {
    return vector ? "std/rt/bare_start1_fv" : "std/rt/bare_start1_f";
  }
  return vector ? "std/rt/bare_start1_v" : "std/rt/bare_start1";
}

static const char *compile_bare_start(const CompilerOptions *options,
                                      int rv32e) {
  int vector = compile_isa_has_vector(options);
  MtlcBoardDescription board;
  char path[1024];
  if (options->board && compile_board_path(options, path, sizeof(path)) &&
      compile_parse_board(path, &board)) {
    if (board_desc_is_supervisor(&board)) {
      return "std/rt/bare_start_s";
    }
    if (board_desc_one_hart(&board)) {
      return compile_bare_start_one_hart(options, rv32e, vector);
    }
  }
  if (rv32e) {
    return vector ? "std/rt/bare_start_ev" : "std/rt/bare_start_e";
  }
  if (compile_isa_has_f(options)) {
    return vector ? "std/rt/bare_start_fv" : "std/rt/bare_start_f";
  }
  return vector ? "std/rt/bare_start_v" : "std/rt/bare_start";
}

static int compile_isa_lacks_m(const CompilerOptions *options) {
  RiscvIsa isa;
  return options->isa && riscv_isa_parse(options->isa, &isa) &&
         (isa.extensions & RISCV_EXT_M) == 0;
}

static int g_compile_fenv;

static int compile_program_imports(ASTNode *program, const char *name) {
  Program *data = program ? (Program *)program->data : NULL;
  size_t i;
  for (i = 0; data && i < data->declaration_count; i++) {
    ASTNode *node = data->declarations[i];
    ImportDeclaration *import_decl;
    if (!node || node->type != AST_IMPORT || !node->data) {
      continue;
    }
    import_decl = (ImportDeclaration *)node->data;
    if (import_decl->module_name &&
        strcmp(import_decl->module_name, name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int compile_program_defines(ASTNode *program, const char *name) {
  Program *data = program ? (Program *)program->data : NULL;
  size_t i;
  for (i = 0; data && i < data->declaration_count; i++) {
    ASTNode *node = data->declarations[i];
    FunctionDeclaration *function;
    if (!node || node->type != AST_FUNCTION_DECLARATION || !node->data) {
      continue;
    }
    function = (FunctionDeclaration *)node->data;
    if (function->name && !function->is_extern && function->body &&
        strcmp(function->name, name) == 0) {
      return 1;
    }
  }
  return 0;
}

static size_t compile_uefi_runtime_imports(ASTNode *program,
                                           const char **auto_imports) {
  size_t count = 0;
  if (!mtlc_target_is_uefi(mtlc_target())) {
    return 0;
  }
  auto_imports[count++] = "std/rt/uefi";
  if (!compile_program_defines(program, "efi_main") &&
      compile_program_defines(program, "main")) {
    auto_imports[count++] = "std/rt/uefi_main";
  }
  return count;
}

typedef struct {
  char **paths;
  size_t count;
  size_t capacity;
} CompileScannedFiles;

#define COMPILE_FENV_SCAN_LIMIT 2048

static int compile_scan_visit(CompileScannedFiles *seen, const char *path) {
  char **grown;
  size_t i;
  if (seen->count >= COMPILE_FENV_SCAN_LIMIT) {
    return 0;
  }
  for (i = 0; i < seen->count; i++) {
    if (strcmp(seen->paths[i], path) == 0) {
      return 0;
    }
  }
  if (seen->count == seen->capacity) {
    size_t capacity = seen->capacity ? seen->capacity * 2 : 32;
    grown = realloc(seen->paths, capacity * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    seen->paths = grown;
    seen->capacity = capacity;
  }
  seen->paths[seen->count] = strdup(path);
  if (!seen->paths[seen->count]) {
    return 0;
  }
  seen->count++;
  return 1;
}

static char *compile_read_text(const char *path) {
  FILE *file = fopen(path, "rb");
  char *text;
  long size;
  if (!file) {
    return NULL;
  }
  fseek(file, 0, SEEK_END);
  size = ftell(file);
  fseek(file, 0, SEEK_SET);
  text = size >= 0 ? malloc((size_t)size + 1) : NULL;
  if (!text || fread(text, 1, (size_t)size, file) != (size_t)size) {
    free(text);
    fclose(file);
    return NULL;
  }
  fclose(file);
  text[size] = '\0';
  return text;
}

static int compile_file_imports_fenv(CompileScannedFiles *seen,
                                     const char *path) {
  const char *base = mettle_path_base(path);
  int dir = base > path ? (int)(base - path - 1) : 0;
  char *text;
  char *at;
  int found;
  if (!compile_scan_visit(seen, path) || !(text = compile_read_text(path))) {
    return 0;
  }
  found = strstr(text, "\"std/fenv\"") != NULL;
  for (at = strstr(text, "import"); !found && at;
       at = strstr(at + 6, "import")) {
    char *name = at + 6;
    char *end;
    char child[4096];
    while (*name == ' ' || *name == '\t') {
      name++;
    }
    if (*name != '"' || strncmp(name + 1, "std/", 4) == 0 ||
        !(end = strchr(name + 1, '"'))) {
      continue;
    }
    if (snprintf(child, sizeof(child), "%.*s%s%.*s%s", dir, path,
                 base > path ? "/" : "", (int)(end - name - 1), name + 1,
                 end - name > 7 && strncmp(end - 7, ".mettle", 7) == 0
                     ? ""
                     : ".mettle") < (int)sizeof(child)) {
      found = compile_file_imports_fenv(seen, child);
    }
  }
  free(text);
  return found;
}

static int compile_modules_import_fenv(const char *path) {
  CompileScannedFiles seen = {0};
  int found = path && compile_file_imports_fenv(&seen, path);
  size_t i;
  for (i = 0; i < seen.count; i++) {
    free(seen.paths[i]);
  }
  free(seen.paths);
  return found;
}

static int compile_resolved_fenv(void) {
  static const char name[] = "std/fenv.mettle";
  size_t length = sizeof(name) - 1;
  size_t i;
  for (i = 0; i < import_resolver_file_count(); i++) {
    const char *path = import_resolver_file_at(i);
    size_t have = path ? strlen(path) : 0;
    if (have >= length && strcmp(path + have - length, name) == 0) {
      return 1;
    }
  }
  return 0;
}

static const char *compile_softfloat_module(void) {
  return g_compile_fenv ? "std/rt/softfloat_fe" : "std/rt/softfloat";
}

static int g_compile_fenv_fcsr;
static int g_compile_fused_bits;

static int compile_board_path(const CompilerOptions *options, char *path,
                              size_t capacity);
static int compile_parse_board(const char *path, MtlcBoardDescription *board);

static unsigned long long
compile_isa_extensions(const CompilerOptions *options) {
  MtlcBoardDescription board;
  char path[1024];
  const char *text = options->isa;
  RiscvIsa isa;
  if (!text && options->board &&
      compile_board_path(options, path, sizeof(path)) &&
      compile_parse_board(path, &board)) {
    text = board_desc_isa_for(&board, mtlc_target()->code_bits);
  }
  if (!text) {
    return RISCV_EXT_DEFAULT;
  }
  return riscv_isa_parse(text, &isa) ? isa.extensions : 0;
}

static int compile_fenv_has_fcsr(const CompilerOptions *options) {
  return (compile_isa_extensions(options) & (RISCV_EXT_F | RISCV_EXT_ZFINX)) !=
         0;
}

static size_t compile_fused_imports(const CompilerOptions *options,
                                    const char **imports) {
  unsigned long long extensions = compile_isa_extensions(options);
  g_compile_fused_bits = (extensions & RISCV_EXT_D)   ? 64
                         : (extensions & RISCV_EXT_F) ? 32
                                                      : 0;
  if (g_compile_fused_bits == 64) {
    imports[0] =
        mtlc_target()->code_bits == 64 ? "std/rt/fma_d" : "std/rt/fma_d32";
  } else if (g_compile_fused_bits == 32) {
    imports[0] = "std/rt/fma_f";
  }
  return g_compile_fused_bits != 0;
}

static size_t compile_fenv_imports(const CompilerOptions *options,
                                   const char **imports) {
  if (!g_compile_fenv) {
    return 0;
  }
  g_compile_fenv_fcsr = compile_fenv_has_fcsr(options);
  imports[0] = g_compile_fenv_fcsr ? "std/rt/fenv_f" : "std/rt/fenv_soft";
  return 1;
}

static const char *compile_softfloat_products(const CompilerOptions *options,
                                              int rv32e) {
  if (compile_isa_lacks_m(options)) {
    return "std/rt/softfloat_port";
  }
  if (mtlc_target()->code_bits == 64) {
    return "std/rt/softfloat_rv64";
  }
  return rv32e ? "std/rt/softfloat_rv32e" : "std/rt/softfloat_rv32";
}

static int compile_riscv_crash_report(const CompilerOptions *options) {
  int riscv = mtlc_target()->arch == MTLC_TARGET_ARCH_RISCV64 ||
              mtlc_target()->arch == MTLC_TARGET_ARCH_RISCV32;
  if (!riscv || !options->generate_crash_report ||
      (options->release && options->generate_crash_report != 2)) {
    return 0;
  }
  if (mtlc_target_is_riscv_linux(mtlc_target())) {
    return options->building_executable;
  }
  return options->board != NULL &&
         !(options->riscv_library && !options->flat_output);
}

static int compile_crash_level_named(const char *name) {
  if (strcmp(name, "full") == 0) {
    return 1;
  }
  if (strcmp(name, "addresses") == 0) {
    return 2;
  }
  return strcmp(name, "trap") == 0 ? 3 : 0;
}

static int compile_board_crash_level(const CompilerOptions *options) {
  MtlcBoardDescription board;
  char path[1024];
  if (!options->board || !compile_board_path(options, path, sizeof(path)) ||
      !compile_parse_board(path, &board)) {
    return 1;
  }
  if (board.crash_report[0]) {
    return compile_crash_level_named(board.crash_report);
  }
  if (board.ram_size < 16384 ||
      (board.flash_size != MTLC_BOARD_DESC_NONE && board.flash_size < 65536)) {
    return 2;
  }
  return 1;
}

static int compile_board_vectored_traps(const CompilerOptions *options) {
  MtlcBoardDescription board;
  char path[1024];
  if (!options->board || !compile_board_path(options, path, sizeof(path)) ||
      !compile_parse_board(path, &board)) {
    return 0;
  }
  return board.trap_align > 4;
}

static int compile_riscv_crash_level(const CompilerOptions *options) {
  if (!compile_riscv_crash_report(options) ||
      mtlc_target_is_riscv_linux(mtlc_target())) {
    return 1;
  }
  if (options->crash_report_level) {
    return compile_crash_level_named(options->crash_report_level);
  }
  return compile_board_crash_level(options);
}

static size_t compile_bare_crash_imports(const CompilerOptions *options,
                                         const char **imports) {
  int level;
  int supervisor;
  int vectored;
  if (!compile_riscv_crash_report(options)) {
    imports[0] = "std/rt/bare_trap";
    return 1;
  }
  level = compile_riscv_crash_level(options);
  if (level == 3) {
    imports[0] = "std/rt/bare_crash_trap";
    return 1;
  }
  supervisor = compile_board_supervisor(options);
  vectored = !supervisor && compile_board_vectored_traps(options);
  if (level == 2) {
    imports[0] = "std/rt/bare_crash_addr_check";
    imports[1] = supervisor ? "std/rt/bare_crash_addr_entry_s"
                 : vectored ? "std/rt/bare_crash_addr_entry_v"
                            : "std/rt/bare_crash_addr_entry";
    return 2;
  }
  imports[0] = "std/rt/bare_crash_check";
  imports[1] = supervisor ? "std/rt/bare_crash_entry_s"
               : vectored ? "std/rt/bare_crash_entry_v"
                          : "std/rt/bare_crash_entry";
  return 2;
}

static int compile_riscv_safe_map(const CompilerOptions *options) {
  if (!options->safe || !compile_targets_riscv()) {
    return 0;
  }
  if (mtlc_target_is_riscv_linux(mtlc_target())) {
    return options->building_executable;
  }
  return compile_targets_bare_runtime() && options->board != NULL &&
         !(options->riscv_library && !options->flat_output);
}

static size_t compile_bare_runtime_imports(const CompilerOptions *options,
                                           const char **auto_imports,
                                           char *board_module,
                                           size_t board_capacity) {
  size_t count = 0;
  size_t i;
  int rv32e;
  if (mtlc_target_is_riscv_linux(mtlc_target())) {
    auto_imports[count++] = "std/rt/linux";
    auto_imports[count++] = compile_riscv_crash_report(options)
                                ? "std/rt/linux_crash"
                                : "std/rt/linux_check";
    auto_imports[count++] = "std/rt/linux_thread";
    auto_imports[count++] = "std/rt/linux_net";
    if (mtlc_target()->code_bits == 32) {
      auto_imports[count++] = "std/rt/linux_sys32";
    }
    auto_imports[count++] = mtlc_target()->code_bits == 32
                                ? "std/rt/linux_cfmt32"
                                : "std/rt/linux_cfmt64";
    auto_imports[count++] = compile_linux_jmp(options);
    auto_imports[count++] = compile_softfloat_module();
    count += compile_fenv_imports(options, auto_imports + count);
    auto_imports[count++] = compile_softfloat_products(options, 0);
    count += compile_fused_imports(options, auto_imports + count);
    auto_imports[count++] = "std/rt/libm";
    if (riscv_hosted_needs_thread_locals(
            (const char *const *)options->link_arguments,
            options->link_argument_count)) {
      auto_imports[count++] = "std/rt/linux_tls";
    }
    if (options->pie) {
      auto_imports[count++] = "std/rt/linux_pie";
    }
    if (compile_riscv_safe_map(options)) {
      auto_imports[count++] = "std/rt/safemap_linux";
    }
    return count;
  }
  if (!compile_targets_bare_runtime()) {
    return 0;
  }
  rv32e = compile_isa_has_e(options);
  auto_imports[count++] = compile_bare_start(options, rv32e);
  count += compile_bare_crash_imports(options, auto_imports + count);
  auto_imports[count++] = compile_board_supervisor(options)
                              ? "std/rt/bare_csr_s"
                              : "std/rt/bare_csr";
  auto_imports[count++] = "std/rt/bare";
  auto_imports[count++] = compile_softfloat_module();
  count += compile_fenv_imports(options, auto_imports + count);
  auto_imports[count++] = compile_softfloat_products(options, rv32e);
  count += compile_fused_imports(options, auto_imports + count);
  auto_imports[count++] = "std/rt/libm";
  if (!compile_riscv_crash_report(options) && options->board &&
      !(options->riscv_library && !options->flat_output) &&
      (!options->release || options->safe)) {
    auto_imports[count++] = "std/rt/bare_check";
  }
  if (compile_riscv_safe_map(options)) {
    auto_imports[count++] = "std/rt/safemap_bare";
  }
  if (options->board && board_name_is_file(options->board) &&
      !(options->riscv_library && !options->flat_output)) {
    if (!realpath(options->board, board_module)) {
      return count;
    }
    board_module[strlen(board_module) - 7] = '\0';
    auto_imports[count++] = board_module;
    return count;
  }
  if (!options->board || (options->riscv_library && !options->flat_output) ||
      (size_t)snprintf(board_module, board_capacity, "std/board/%s",
                       options->board) >= board_capacity) {
    return count;
  }
  for (i = 0; board_module[i]; i++) {
    if (board_module[i] == '-') {
      board_module[i] = '_';
    }
  }
  auto_imports[count++] = board_module;
  return count;
}

static int compile_source_names_parallel(const char *path) {
  FILE *file = path ? fopen(path, "rb") : NULL;
  char chunk[4096];
  const char *key = "@parallel";
  size_t matched = 0;
  size_t got;
  int found = 0;
  if (!file) {
    return 0;
  }
  while (!found && (got = fread(chunk, 1, sizeof(chunk), file)) > 0) {
    for (size_t k = 0; k < got && !found; k++) {
      matched = chunk[k] == key[matched] ? matched + 1
                : chunk[k] == key[0]     ? 1
                                         : 0;
      found = key[matched] == '\0';
    }
  }
  fclose(file);
  return found;
}

static int compile_riscv_runtime_profile(const CompilerOptions *options) {
  return options->profile_runtime || options->profile_blocks ||
         options->profile_runtime_ops;
}

static void compile_prepend_auto_imports(const CompilerOptions *options,
                                         ASTNode *program) {
  const char *auto_imports[29];
  char board_module[4096];
  size_t auto_import_count = 0;
  g_compile_fenv =
      compile_targets_riscv() &&
      (compile_program_imports(program, "std/fenv") ||
       compile_modules_import_fenv(options->input_filename));
  if (compile_riscv_runtime_profile(options) &&
      mtlc_target_is_riscv_linux(mtlc_target())) {
    auto_imports[auto_import_count++] = "std/rt/profile_runtime_linux";
  } else if (compile_riscv_runtime_profile(options) &&
             compile_targets_bare_runtime()) {
    auto_imports[auto_import_count++] = "std/rt/profile_runtime_bare";
  } else if (options->pgo_gen && mtlc_target_is_riscv_linux(mtlc_target())) {
    auto_imports[auto_import_count++] = "std/rt/profile_linux";
  } else if (options->pgo_gen && compile_targets_bare_runtime()) {
    auto_imports[auto_import_count++] = "std/rt/profile_bare";
  }
  if (options->measure_cycles) {
    auto_imports[auto_import_count++] = "std/cycles";
  }
  if (options->record_trace && mtlc_target_is_riscv_linux(mtlc_target())) {
    auto_imports[auto_import_count++] = "std/rt/trace_linux";
  }
  if (mtlc_target_is_riscv_linux(mtlc_target()) &&
      compile_source_names_parallel(options->input_filename)) {
    auto_imports[auto_import_count++] = "std/rt/linux_parallel";
  }
  if (options->prelude) {
    auto_imports[auto_import_count++] = "std/prelude";
  }
  const char *fenv_hooks = NULL;
  if (options->emit_arm64 || mtlc_target()->arch == MTLC_TARGET_ARCH_AARCH64) {
    fenv_hooks = "std/rt/fenv_a64";
  } else if (mtlc_target()->arch == MTLC_TARGET_ARCH_X86_64) {
    fenv_hooks = "std/rt/fenv_x86";
  }
  if (fenv_hooks && (compile_program_imports(program, "std/fenv") ||
                     compile_modules_import_fenv(options->input_filename))) {
    auto_imports[auto_import_count++] = fenv_hooks;
  }
  if (options->native_heap && !compile_targets_riscv()) {
    auto_imports[auto_import_count++] = "std/alloc";
  }
  if (options->leaks && !compile_targets_riscv()) {
    auto_imports[auto_import_count++] = "std/rt/leaks";
  }
  auto_import_count += compile_bare_runtime_imports(
      options, auto_imports + auto_import_count, board_module,
      sizeof(board_module));
  auto_import_count +=
      compile_uefi_runtime_imports(program, auto_imports + auto_import_count);
  for (size_t ai = 0; ai < auto_import_count; ai++) {
    Program *prog_data = (Program *)program->data;
    SourceLocation auto_loc = {0, 0, NULL};
    ASTNode *auto_import = ast_create_import_declaration(
        auto_imports[ai], NULL, NULL, 0, auto_loc);
    if (auto_import) {
      ASTNode **grown =
          realloc(prog_data->declarations,
                  (prog_data->declaration_count + 1) * sizeof(ASTNode *));
      if (grown) {
        memmove(grown + 1, grown,
                prog_data->declaration_count * sizeof(ASTNode *));
        grown[0] = auto_import;
        prog_data->declarations = grown;
        prog_data->declaration_count++;
        ast_add_child(program, auto_import);
      } else {
        ast_destroy_node(auto_import);
      }
    }
  }
}

int target_argument_is_description(const char *argument) {
  size_t length = argument ? strlen(argument) : 0;
  return length > 7 && strcmp(argument + length - 7, ".mettle") == 0;
}

int load_target_description(CompilerOptions *options) {
  const char *path = options ? options->target_desc_path : NULL;
  char *source = NULL;
  ErrorReporter *reporter = NULL;
  Lexer *lexer = NULL;
  Parser *parser = NULL;
  ASTNode *program = NULL;
  MtlcTargetDescription description;
  char error[512];
  int ok = 0;
  if (!path) {
    return 1;
  }
  source = read_file(path);
  if (!source) {
    fprintf(stderr, "Error: Could not read target description '%s'\n", path);
    return 0;
  }
  reporter = error_reporter_create(path, source);
  lexer = lexer_create(source);
  parser = lexer && reporter ? parser_create_with_error_reporter(lexer, reporter)
                             : NULL;
  if (!lexer || !reporter || !parser) {
    fprintf(stderr, "Error: could not set up to read '%s'\n", path);
    goto done;
  }
  program = parser_parse_program(parser);
  if (!program || parser->had_error || error_reporter_has_errors(reporter)) {
    error_reporter_print_errors(reporter);
    goto done;
  }
  if (!target_desc_read(program, &description, error, sizeof(error))) {
    fprintf(stderr, "Error: target description '%s': %s\n", path, error);
    goto done;
  }
  if (!mtlc_target_describe(&description, error, sizeof(error))) {
    fprintf(stderr, "Error: target description '%s': %s\n", path, error);
    goto done;
  }
  if (mtlc_target()->arch == MTLC_TARGET_ARCH_AARCH64 &&
      !options->emit_arm64) {
    options->emit_arm64_obj = 1;
  }
  ok = 1;
done:
  if (program) {
    ast_destroy_node(program);
  }
  if (parser) {
    parser_destroy(parser);
  }
  if (lexer) {
    lexer_destroy(lexer);
  }
  if (reporter) {
    error_reporter_destroy(reporter);
  } else {
    free(source);
  }
  return ok;
}

static int compile_run_effects(IRProgram *ir_program, TypeChecker *type_checker,
                               const CompilerOptions *options,
                               ErrorReporter *error_reporter,
                               IREffectResults **effect_results) {
  if (!ir_program_declares_effects(ir_program) &&
      type_checker->effect_obligation_count == 0 && !options->report_effects &&
      !options->effect_budget_set && !options->explain && !options->why_mode) {
    return 1;
  }
  IREffectInput effect_input;
  long long effect_steps = 0;
  IREffectDecl *effect_decls =
      calloc(type_checker->effect_count ? type_checker->effect_count : 1,
             sizeof(IREffectDecl));
  IREffectObligation *obligations = calloc(
      type_checker->effect_obligation_count
          ? type_checker->effect_obligation_count
          : 1,
      sizeof(IREffectObligation));
  int effects_ok = effect_decls && obligations;
  if (effects_ok) {
    for (size_t i = 0; i < type_checker->effect_count; i++) {
      effect_decls[i].name = type_checker->effects[i].name;
      effect_decls[i].site = type_checker->effects[i].site;
      effect_decls[i].is_builtin = type_checker->effects[i].is_builtin;
      effect_decls[i].is_exported = type_checker->effects[i].is_exported;
    }
    for (size_t i = 0; i < type_checker->effect_obligation_count; i++) {
      obligations[i].function = type_checker->effect_obligations[i].function;
      obligations[i].signature =
          type_checker->effect_obligations[i].signature;
      obligations[i].location = type_checker->effect_obligations[i].location;
    }
    memset(&effect_input, 0, sizeof(effect_input));
    effect_input.effects = effect_decls;
    effect_input.effect_count = type_checker->effect_count;
    effect_input.obligations = obligations;
    effect_input.obligation_count = type_checker->effect_obligation_count;
    effect_input.instrument = options->check_effects || options->test_mode ||
                              options->trace_function != NULL ||
                              ir_verify_enabled();
    effect_input.library_build = options->shared_output;
    effect_input.report = options->report_effects ? stdout : NULL;
    if (options->why_mode) {
      effect_input.why_function = options->why_subject;
      effect_input.why_effect = options->why_what;
      effect_input.why_out = stdout;
    }
    effects_ok = ir_effects_run(ir_program, &effect_input, error_reporter,
                                effect_results, &effect_steps);
  }
  free(effect_decls);
  free(obligations);
  if (!effects_ok) {
    if (error_reporter_has_errors(error_reporter)) {
      error_reporter_print_errors(error_reporter);
    } else {
      fprintf(stderr, "Error: could not analyse the program's effects\n");
    }
    return 0;
  }
  if (options->why_mode) {
    return 2;
  }
  if (options->effect_budget_set && effect_steps > options->effect_budget) {
    fprintf(stderr,
            "error[F0005]: the effect pass spent %lld steps, more than the "
            "%lld --effect-budget allows\n",
            effect_steps, options->effect_budget);
    fprintf(stderr,
            "  help: --report-effects prints what the pass settled\n");
    return 0;
  }
  return 1;
}

static int compile_run_rules(IRProgram *ir_program, TypeChecker *type_checker,
                             const CompilerOptions *options,
                             ErrorReporter *error_reporter, ASTNode *program,
                             const char *input_filename,
                             IREffectResults *effect_results,
                             int *machine_rules_pending) {
  if (!ir_program_has_rules(ir_program) && !options->report_rules) {
    return 1;
  }
  IRRuleImage rule_image;
  char *rule_error = NULL;
  IRRuleStats rule_stats;
  int rules_ok;
  if (!rule_reflect_build(type_checker, program, input_filename,
                          mtlc_target()->triple, effect_results, &rule_image,
                          &rule_error)) {
    fprintf(stderr, "Error: %s\n",
            rule_error ? rule_error : "could not reflect the program");
    free(rule_error);
    return 0;
  }
  ir_rules_set_apply_fixes(options->apply_rule_fixes);
  rules_ok = ir_rules_run_kind(
      ir_program, &rule_image, error_reporter,
      options->report_rules ? stdout : NULL,
      options->rule_budget_set ? options->rule_budget : 0,
      options->test_mode, IR_RULE_OVER_PROGRAM, &rule_stats);
  ir_rule_image_free(&rule_image);
  if ((*machine_rules_pending) ||
      ir_program_has_rules_of(ir_program, IR_RULE_OVER_TRACE)) {
    ir_program_drop_rules_except(ir_program, main_keep_machine_rule);
  } else {
    ir_program_drop_rules(ir_program);
  }
  if (!rules_ok) {
    error_reporter_print_errors(error_reporter);
    if (options->apply_rule_fixes && ir_rules_proposal_count() > 0) {
      int applied = ir_rules_apply_fixes(stdout);
      if (applied > 0) {
        fprintf(stdout,
                "%d line%s rewritten; build again to check the result\n",
                applied, applied == 1 ? "" : "s");
      }
    }
    return 0;
  }
  return 1;
}

#define COMPILE_CONTINUE (-1)

typedef struct {
  const char *input_filename;
  const char *output_filename;
  CompilerOptions *options;
  CompilerProfile profile;
  double phase_start;
  char *source;
  ErrorReporter *error_reporter;
  Lexer *lexer;
  Parser *parser;
  SymbolTable *symbol_table;
  TypeChecker *type_checker;
  RegisterAllocator *register_allocator;
  DebugInfo *debug_info;
  CodeGenerator *code_generator;
  ASTNode *program;
  IRProgram *ir_program;
  char *ir_error_message;
  IREffectResults *effect_results;
  IRTwinSnapshots *twin_snapshots;
  int arm64_object_output;
  int machine_rules_pending;
  int expand_after_passes;
  int explain_forced_for_rules;
  int emit_safety_checks;
  MetaStageReport meta_report;
} CompileContext;

typedef int (*CompileStage)(CompileContext *ctx);

static const char *compile_session_open(CompileContext *ctx) {
  ctx->lexer = lexer_create(ctx->source);
  ctx->symbol_table = symbol_table_create();
  ctx->register_allocator = register_allocator_create();
  if (!ctx->lexer || !ctx->symbol_table || !ctx->register_allocator) {
    return "Failed to initialize compiler components";
  }

  ctx->parser =
      parser_create_with_error_reporter(ctx->lexer, ctx->error_reporter);
  if (ctx->parser) {
    ctx->parser->gpu_mode = ctx->options->emit_ptx ||
                            ctx->options->emit_spirv ||
                            ctx->options->emit_metal;
  }
  ctx->type_checker = type_checker_create_with_error_reporter(
      ctx->symbol_table, ctx->error_reporter);
  type_checker_set_launch_report(ctx->options->report_launches);
  type_checker_set_allow_faults(ctx->options->allow_faults);
  type_checker_set_stdlib_directory(
      ctx->options->stdlib_directory && ctx->options->stdlib_directory[0]
          ? ctx->options->stdlib_directory
          : "stdlib");
  type_checker_set_gpu_type_report(ctx->options->report_gpu_types ||
                                   ctx->options->explain ||
                                   ctx->options->explain_all);
  if (!ctx->parser || !ctx->type_checker) {
    return "Failed to initialize parser or type checker";
  }
  ctx->type_checker->device_module = ctx->options->emit_ptx ||
                                     ctx->options->emit_spirv ||
                                     ctx->options->emit_metal;

  if (compile_wants_debug_info(ctx->options)) {
    ctx->debug_info =
        debug_info_create(ctx->input_filename, ctx->output_filename);
    if (!ctx->debug_info) {
      return "Failed to initialize debug information";
    }
    ctx->code_generator = code_generator_create_with_debug(ctx->debug_info);
  } else {
    ctx->code_generator = code_generator_create();
  }
  if (!ctx->code_generator) {
    return "Failed to initialize code generator";
  }
  return NULL;
}

static void compile_session_configure(CompileContext *ctx) {
  CompilerOptions *options = ctx->options;
  if (ctx->debug_info) {
    code_generator_set_debug_sidecar_emission(
        ctx->code_generator, compile_wants_debug_sidecar(options));
  }
  code_generator_set_stack_trace_support(
      ctx->code_generator, options->generate_stack_trace_support ? 1 : 0);
  code_generator_set_crash_report(
      ctx->code_generator,
      (options->generate_crash_report && options->building_executable &&
       !options->flat_output && !mtlc_target()->freestanding)
          ? 1
          : 0);
  code_generator_set_eliminate_unreachable_functions(
      ctx->code_generator, options->release ? 1 : 0);
  code_generator_set_assume_no_signed_overflow(
      ctx->code_generator, options->assume_no_signed_overflow);
  code_generator_set_profile_runtime(
      ctx->code_generator,
      (compiler_options_use_profile_runtime(options) || options->pgo_gen) ? 1
                                                                         : 0);
  code_generator_set_debug_hooks(ctx->code_generator,
                                 options->debug_hooks ? 1 : 0);
  code_generator_set_live(ctx->code_generator, options->live ? 1 : 0);
  ctx->code_generator->whole_program = options->building_executable ? 1 : 0;
}

static void compile_session_close(CompileContext *ctx) {
  ir_machine_set_collect(0);
  ir_machine_reset();
  ir_explain_set_quiet(0);
  if (ctx->options && ctx->options->explain && !ctx->options->optimize) {
    ir_explain_ledger_standalone(ctx->input_filename);
  }
  ir_twins_snapshots_free(ctx->twin_snapshots);
  ctx->twin_snapshots = NULL;
  compiler_set_phase(PROFILE_PHASE_CLEANUP);
  ctx->phase_start = compiler_profile_begin(&ctx->profile);
  if (mettle_env_flag("METTLE_FULL_CLEANUP")) {
    if (ctx->program)
      ast_destroy_node(ctx->program);
    if (ctx->ir_program)
      ir_program_destroy(ctx->ir_program);
    type_checker_destroy(ctx->type_checker);
    symbol_table_destroy(ctx->symbol_table);
  }

  ir_optimize_thread_caches_release();
  free(ctx->ir_error_message);
  ir_effect_results_free(ctx->effect_results);
  code_generator_destroy(ctx->code_generator);
  register_allocator_destroy(ctx->register_allocator);
  parser_destroy(ctx->parser);
  lexer_destroy(ctx->lexer);
  if (ctx->debug_info)
    debug_info_destroy(ctx->debug_info);
  error_reporter_destroy(ctx->error_reporter);
  free(ctx->source);
  compiler_profile_add(&ctx->profile, PROFILE_PHASE_CLEANUP, ctx->phase_start);
}

static int compile_stage_parse(CompileContext *ctx) {
  int parse_ok = 0;
  ctx->options->emit_object = 1;
  compiler_set_phase(PROFILE_PHASE_PARSE);
  ctx->phase_start = compiler_profile_begin(&ctx->profile);
  parse_ok =
      compile_lex_and_parse(ctx->parser, ctx->error_reporter, &ctx->program);
  compiler_profile_add(&ctx->profile, PROFILE_PHASE_PARSE, ctx->phase_start);
  if (!parse_ok) {
    return 1;
  }
  if (ctx->options->dump_ast) {
    compile_dump_ast(ctx->program, ctx->output_filename);
  }
  return COMPILE_CONTINUE;
}

static int compile_board_path(const CompilerOptions *options, char *path,
                              size_t capacity);

static const char *const compile_known_boards[] = {
    "qemu-virt", "sbi", "sifive-e"};

static size_t compile_board_names(const char *directory, char names[][64],
                                  size_t capacity) {
  size_t count = 0;
  size_t i;
  for (i = 0;
       i < sizeof(compile_known_boards) / sizeof(compile_known_boards[0]) &&
       count < capacity;
       i++) {
    char path[1100];
    size_t j;
    FILE *file;
    snprintf(path, sizeof(path), "%s%s.mettle", directory,
             compile_known_boards[i]);
    for (j = strlen(directory); path[j]; j++) {
      if (path[j] == '-') {
        path[j] = '_';
      }
    }
    file = fopen(path, "rb");
    if (file) {
      fclose(file);
      snprintf(names[count++], 64, "%s", compile_known_boards[i]);
    }
  }
  return count;
}

typedef struct {
  const char *board;
  char found[2][1024];
  size_t count;
  char *list;
  size_t list_size;
} PackageBoardSearch;

static int package_board_file(const char *root, const char *name, char *path,
                              size_t capacity) {
  size_t start;
  size_t i;
  FILE *file;
  if ((size_t)snprintf(path, capacity, "%s/board/", root) >= capacity) {
    return 0;
  }
  start = strlen(path);
  if ((size_t)snprintf(path + start, capacity - start, "%s.mettle", name) >=
      capacity - start) {
    return 0;
  }
  for (i = 0; i < 2; i++) {
    size_t j;
    file = fopen(path, "rb");
    if (file) {
      fclose(file);
      return 1;
    }
    for (j = start; path[j]; j++) {
      path[j] = path[j] == '-' ? '_' : path[j];
    }
  }
  return 0;
}

static int package_board_compare(const void *a, const void *b) {
  return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void package_board_list(PackageBoardSearch *search, const char *package,
                               const char *root) {
  char directory[1024];
  char *listing = malloc(65536);
  const char *names[256];
  const char *entry = listing;
  int count;
  int i;
  size_t kept = 0;
  snprintf(directory, sizeof(directory), "%s/board", root);
  count = listing ? mettle_dir_list(directory, listing, 65536) : -1;
  for (i = 0; i < count; i++) {
    size_t length = strlen(entry + 1);
    if (entry[0] == 'f' && length > 7 && kept < 256 &&
        strcmp(entry + 1 + length - 7, ".mettle") == 0) {
      names[kept++] = entry + 1;
    }
    entry += length + 2u;
  }
  qsort(names, kept, sizeof(names[0]), package_board_compare);
  for (i = 0; i < (int)kept; i++) {
    size_t used = strlen(search->list);
    snprintf(search->list + used, search->list_size - used, "%s%.*s (%s)",
             used ? ", " : "", (int)(strlen(names[i]) - 7), names[i],
             package);
  }
  free(listing);
}

static void package_board_visit(const char *package, const char *root,
                                void *data) {
  PackageBoardSearch *search = data;
  char path[1024];
  char real[4096];
  if (search->list) {
    package_board_list(search, package, root);
    return;
  }
  if (!package_board_file(root, search->board, path, sizeof(path)) ||
      !realpath(path, real) || search->count >= 2 ||
      (search->count == 1 && strcmp(real, search->found[0]) == 0)) {
    return;
  }
  snprintf(search->found[search->count++], sizeof(search->found[0]), "%s",
           real);
}

static int compile_package_board(CompilerOptions *options,
                                 const char *input_filename) {
  PackageBoardSearch search;
  memset(&search, 0, sizeof(search));
  search.board = options->board;
  import_resolver_each_package(input_filename, package_board_visit, &search);
  if (search.count == 2) {
    fprintf(stderr,
            "Error: board `%s` is provided by two packages: %s and %s\n",
            options->board, search.found[0], search.found[1]);
    return -1;
  }
  if (search.count == 1) {
    options->board = mettle_strdup(search.found[0]);
    return options->board ? 1 : -1;
  }
  return 0;
}

static int compile_board_exists(CompilerOptions *options,
                                const char *input_filename) {
  char path[1024];
  char names[64][64];
  const char *candidates[64];
  char list[1024] = {0};
  char packaged[1024] = {0};
  PackageBoardSearch search;
  char *near = NULL;
  size_t count;
  size_t i;
  FILE *file;
  int found;
  if (!compile_board_path(options, path, sizeof(path))) {
    return 1;
  }
  file = fopen(path, "rb");
  if (file) {
    fclose(file);
    return 1;
  }
  if (board_name_is_file(options->board)) {
    fprintf(stderr, "Error: cannot read the board file '%s'\n", path);
    return 0;
  }
  found = compile_package_board(options, input_filename);
  if (found != 0) {
    return found > 0;
  }
  memset(&search, 0, sizeof(search));
  search.list = packaged;
  search.list_size = sizeof(packaged);
  import_resolver_each_package(input_filename, package_board_visit, &search);
  *(strrchr(path, '/') + 1) = '\0';
  count = compile_board_names(path, names, 64);
  for (i = 0; i < count; i++) {
    candidates[i] = names[i];
    if (!near && strstr(names[i], options->board)) {
      near = mettle_strdup(names[i]);
    }
    snprintf(list + strlen(list), sizeof(list) - strlen(list), "%s%s",
             i ? ", " : "", names[i]);
  }
  if (!near) {
    near = error_reporter_closest_candidate(options->board, candidates, count);
  }
  if (count && packaged[0]) {
    fprintf(stderr,
            "Error: unknown board `%s`; the boards are %s; packages provide "
            "%s\n",
            options->board, list, packaged);
  } else if (count) {
    fprintf(stderr, "Error: unknown board `%s`; the boards are %s\n",
            options->board, list);
  } else {
    fprintf(stderr, "Error: unknown board `%s`; no boards were found in %s\n",
            options->board, path);
  }
  if (near) {
    fprintf(stderr, "help: did you mean `--board %s`?\n", near);
    free(near);
  }
  return 0;
}

static int compile_board_applies(CompilerOptions *options,
                                 const char *input_filename) {
  if (options && (options->objective || options->core) &&
      !compile_targets_riscv()) {
    fprintf(stderr,
            "Error: --%s chooses what a RISC-V image is optimized for "
            "(riscv64-none, riscv32-none); the %s target has none\n",
            options->objective ? "objective" : "core", mtlc_target()->triple);
    return 0;
  }
  if (options && options->abi && !compile_targets_riscv()) {
    fprintf(stderr,
            "Error: --abi names a RISC-V calling convention; the %s target "
            "has none\n",
            mtlc_target()->triple);
    return 0;
  }
  if (options && options->isa && !compile_targets_riscv()) {
    fprintf(stderr,
            "Error: --isa names the instruction set of a RISC-V image "
            "(riscv64-none, riscv32-none); the %s target has none\n",
            mtlc_target()->triple);
    return 0;
  }
  if (!options || !options->board) {
    return 1;
  }
  if (compile_targets_bare_runtime()) {
    return compile_board_exists(options, input_filename);
  }
  fprintf(stderr,
          "Error: --board names the board of a bare-metal RISC-V image "
          "(riscv64-none, riscv32-none); the %s target has none\n",
          mtlc_target()->triple);
  return 0;
}

static void compile_board_variant_names(const CompilerOptions *options,
                                        ImportResolverOptions *import_options) {
  static char board_name[1024];
  static MtlcBoardDescription board;
  char path[1024];
  const char *base;
  size_t length;
  import_options->board = NULL;
  import_options->board_chip = NULL;
  if (!import_options->target_is_bare || !options || !options->board) {
    return;
  }
  base = mettle_path_base(options->board);
  snprintf(board_name, sizeof(board_name), "%s", base);
  length = strlen(board_name);
  if (board_name_is_file(options->board) && length > 7) {
    board_name[length - 7] = '\0';
  }
  import_options->board = board_name;
  if (compile_board_path(options, path, sizeof(path)) &&
      compile_parse_board(path, &board) && board.chip[0]) {
    import_options->board_chip = board.chip;
  }
}

static int compile_stage_imports(CompileContext *ctx) {
  CompilerOptions *options = ctx->options;
  ImportResolverOptions import_options = {0};
  int imports_ok = 0;
  if (!compile_board_applies(options, ctx->input_filename)) {
    return 1;
  }
  if (options) {
    import_options.import_directories = options->import_directories;
    import_options.import_directory_count = options->import_directory_count;
    import_options.stdlib_directory =
        (options->stdlib_directory && options->stdlib_directory[0] != '\0')
            ? options->stdlib_directory
            : "stdlib";
  } else {
    import_options.stdlib_directory = "stdlib";
  }
  import_options.target_is_elf =
      (options && (options->emit_arm64 || options->emit_arm64_obj)) ||
      compile_targets_riscv() || host_target_is_posix();
  import_options.target_is_macos = host_target_is_macho();
  import_options.target_is_bare = compile_targets_bare_runtime();
  import_options.target_is_uefi = mtlc_target_is_uefi(mtlc_target());
  compile_board_variant_names(options, &import_options);
  import_options.target_riscv_linux_bits =
      mtlc_target_is_riscv_linux(mtlc_target()) ? mtlc_target()->code_bits : 0;
  import_options.target_riscv_bare =
      compile_targets_riscv() && !mtlc_target_is_riscv_linux(mtlc_target());
  import_options.target_riscv_bits =
      compile_targets_riscv() ? mtlc_target()->code_bits : 0;
  import_options.runtime_directory =
      options ? options->runtime_directory : NULL;
  import_options.target_is_arm64 =
      (options && (options->emit_arm64 || options->emit_arm64_obj)) ||
      mtlc_target()->format == BINARY_TARGET_FORMAT_ELF_ARM64 ||
      mtlc_target()->format == BINARY_TARGET_FORMAT_MACHO_ARM64;
  import_options.gpu_provider_metal =
      options && (options->gpu_provider == 2 ||
                  (options->gpu_provider == 0 && host_target_is_macho()));

  compiler_set_phase(PROFILE_PHASE_PRELUDE);
  ctx->phase_start = compiler_profile_begin(&ctx->profile);
  compile_prepend_auto_imports(options, ctx->program);
  compiler_profile_add(&ctx->profile, PROFILE_PHASE_PRELUDE, ctx->phase_start);

  compiler_set_phase(PROFILE_PHASE_IMPORTS);
  ctx->phase_start = compiler_profile_begin(&ctx->profile);
  imports_ok = compile_resolve_imports(ctx->program, ctx->input_filename,
                                       ctx->error_reporter, &import_options);
  compiler_profile_add(&ctx->profile, PROFILE_PHASE_IMPORTS, ctx->phase_start);
  if (imports_ok && compile_targets_riscv() && !g_compile_fenv &&
      compile_resolved_fenv()) {
    fprintf(stderr,
            "Error: a module of this program imports std/fenv; import "
            "\"std/fenv\" in the main file too, so that the build takes "
            "the float routines that keep the flags\n");
    return 1;
  }
  return imports_ok ? COMPILE_CONTINUE : 1;
}

static int compile_stage_monomorphize(CompileContext *ctx) {
  int mono_ok = 0;
  compiler_set_phase(PROFILE_PHASE_MONOMORPHIZE);
  ctx->phase_start = compiler_profile_begin(&ctx->profile);
  mono_ok = compile_monomorphize(ctx->program, ctx->error_reporter);
  compiler_profile_add(&ctx->profile, PROFILE_PHASE_MONOMORPHIZE,
                       ctx->phase_start);
  return mono_ok ? COMPILE_CONTINUE : 1;
}

static int compile_stage_metaprograms(CompileContext *ctx) {
  CompilerOptions *options = ctx->options;
  compiler_set_phase(PROFILE_PHASE_MONOMORPHIZE);
  type_checker_set_launch_report(0);
  type_checker_set_gpu_type_report(0);
  int ran = meta_stage_run(ctx->program, ctx->error_reporter,
                           ctx->input_filename, ctx->source,
                           mtlc_target()->triple,
                           options->meta_budget_set ? options->meta_budget : 0,
                           &ctx->meta_report);
  type_checker_set_launch_report(options->report_launches);
  type_checker_set_gpu_type_report(options->report_gpu_types || options->explain ||
                                   options->explain_all);
  if (!ran) {
    error_reporter_print_errors(ctx->error_reporter);
    return 1;
  }
  if (!meta_stage_fold_constants(ctx->program, ctx->error_reporter,
                                 ctx->input_filename, ctx->source,
                                 mtlc_target()->triple, &ctx->meta_report)) {
    error_reporter_print_errors(ctx->error_reporter);
    return 1;
  }
  return COMPILE_CONTINUE;
}

static int compile_stage_metaprogram_report(CompileContext *ctx) {
  CompilerOptions *options = ctx->options;
  if (ctx->meta_report.pending_error) {
    fprintf(stderr, "error[L0001]: the metaprogram could not be built: %s\n",
            ctx->meta_report.pending_error);
    return 1;
  }
  if (options->report_meta) {
    meta_stage_print_report(&ctx->meta_report, stdout);
  }
  if (options->meta_budget_set &&
      ctx->meta_report.steps > options->meta_budget) {
    fprintf(stderr,
            "error[L0001]: metaprograms spent %lld interpreter steps, more "
            "than the %lld --meta-budget allows\n",
            ctx->meta_report.steps, options->meta_budget);
    return 1;
  }
  return COMPILE_CONTINUE;
}

static int compile_stage_type_check(CompileContext *ctx) {
  int tc_ok = 0;
  ir_explain_ledger_set_collect(
      ctx->options->explain,
      ctx->options->explain_all ? NULL : ctx->options->input_filename);
  ir_explain_memory_set_collect(
      ctx->options->explain && ctx->options->optimize,
      ctx->options->explain_all ? NULL : ctx->options->input_filename);
  ir_explain_dispatch_set_collect(
      ctx->options->explain && ctx->options->optimize,
      ctx->options->explain_all ? NULL : ctx->options->input_filename);
  ir_explain_ownership_set_collect(
      ctx->options->explain && ctx->options->optimize,
      ctx->options->explain_all ? NULL : ctx->options->input_filename);

  compiler_set_phase(PROFILE_PHASE_TYPE_CHECK);
  ctx->phase_start = compiler_profile_begin(&ctx->profile);
  tc_ok = compile_type_check(ctx->type_checker, ctx->program,
                             ctx->error_reporter);
  compiler_profile_add(&ctx->profile, PROFILE_PHASE_TYPE_CHECK,
                       ctx->phase_start);
  if (!tc_ok && ctx->meta_report.pending_error) {
    fprintf(stderr, "note: the metaprogram stopped first: %s\n",
            ctx->meta_report.pending_error);
  }
  return tc_ok ? COMPILE_CONTINUE : 1;
}

static int compile_stage_proof_budget(CompileContext *ctx) {
  CompilerOptions *options = ctx->options;
  if (type_checker_proof_ceiling_hit(ctx->type_checker)) {
    fprintf(stderr,
            "warning[P0004]: the declared-type prover stopped after %lld "
            "steps and answered the rest as unknown\n",
            type_checker_proof_steps(ctx->type_checker));
    fprintf(stderr,
            "  help: a proof that needed more than that refuses here the same "
            "way it would if it were false; --report-proofs prints what each "
            "one cost\n");
  }
  if (options->proof_budget_set &&
      type_checker_proof_steps(ctx->type_checker) > options->proof_budget) {
    fprintf(stderr,
            "error[P0003]: the declared-type prover spent %lld steps, more "
            "than the %lld --proof-budget allows\n",
            type_checker_proof_steps(ctx->type_checker),
            options->proof_budget);
    fprintf(stderr,
            "  help: --report-proofs prints what each proof cost\n");
    return 1;
  }
  return COMPILE_CONTINUE;
}

static int compile_stage_type_reports(CompileContext *ctx) {
  CompilerOptions *options = ctx->options;
  if (options->expansion_budget_set &&
      !type_checker_check_expansion_budget(ctx->type_checker,
                                           options->expansion_budget)) {
    error_reporter_print_errors(ctx->error_reporter);
    return 1;
  }
  if (options->report_expansion) {
    type_checker_report_expansion(ctx->type_checker, stdout);
  }
  if (options->report_proofs) {
    type_checker_report_proofs(ctx->type_checker, stdout);
  }
  if (options->explain_view || options->explain_fragment) {
    size_t line = 0;
    const char *owner = NULL;
    const char *detail = NULL;
    for (size_t i = 0;
         type_checker_gpu_type_note_at(i, &line, &owner, &detail); i++) {
      ir_explain_layout_note(line, owner, detail);
    }
    ir_explain_layout_total(type_checker_gpu_type_note_total());
  } else if (options->report_gpu_types ||
             ((options->explain || options->explain_all) &&
              type_checker_gpu_type_note_total() > 0)) {
    type_checker_print_gpu_type_report(options->explain_view_text ? stdout
                                                                  : stderr);
  }
  if (options->why_mode && options->why_subject &&
      (options->why_subject[0] >= '0' && options->why_subject[0] <= '9')) {
    return type_checker_why_proof(ctx->type_checker, options->why_subject,
                                  options->why_what, stdout)
               ? 0
               : 1;
  }
  return COMPILE_CONTINUE;
}

static int compile_stage_ownership(CompileContext *ctx) {
  int ok = 0;
  ownership_reset();
  ownership_set_apply_fixes(ctx->options->apply_rule_fixes);
  ownership_set_report_focus(ctx->options->explain_all
                                 ? NULL
                                 : ctx->options->input_filename);
  ok = ownership_run(ctx->type_checker, ctx->program, ctx->error_reporter);
  if (ctx->options->ownership_json) {
    ownership_print_editor_json(stdout);
    if (!ok) {
      error_reporter_print_errors(ctx->error_reporter);
    }
    return ok ? 0 : 1;
  }
  if (ctx->options->print_fixes) {
    return ownership_print_fixed_source(stdout, ctx->options->input_filename)
               ? 0
               : 1;
  }
  if (ok) {
    return COMPILE_CONTINUE;
  }
  error_reporter_print_errors(ctx->error_reporter);
  if (ctx->options->apply_rule_fixes) {
    int applied = ownership_write_fixes(stdout);
    if (applied > 0) {
      fprintf(stdout, "fix: wrote %d edit%s; compile again to check them\n",
              applied, applied == 1 ? "" : "s");
    }
  }
  return 1;
}

static int expand_keep_declaration(const ASTNode *declaration,
                                   const void *context) {
  const char *want = (const char *)context;
  const char *have = declaration ? declaration->location.filename : NULL;
  if (!want || !have) {
    return 0;
  }
  for (; *want && *have; want++, have++) {
    char a = *want == '\\' ? '/' : *want;
    char b = *have == '\\' ? '/' : *have;
    if (a != b) {
      return 0;
    }
  }
  return *want == *have;
}

static int compile_stage_expand(CompileContext *ctx) {
  size_t unprintable = 0;
  if (!ctx->options->expand_mode) {
    return COMPILE_CONTINUE;
  }
  ast_print_set_notes(ownership_note, ownership_block_end_note);
  if (ctx->options->expand_focus) {
    ast_print_set_filter(expand_keep_declaration, ctx->input_filename);
  }
  unprintable = ast_print_program(stdout, ctx->program, expand_annotate,
                                  ctx->type_checker);
  ast_print_set_filter(NULL, NULL);
  ast_print_set_notes(NULL, NULL);
  if (unprintable > 0) {
    fprintf(stderr,
            "\nnote: %zu node%s had no source form and were printed as "
            "marked comments; this output is not a complete program\n",
            unprintable, unprintable == 1 ? "" : "s");
  }
  if (meta_stage_has_passes()) {
    meta_stage_capture_passes(ctx->type_checker);
    ctx->options->optimize = 1;
    ctx->expand_after_passes = 1;
    return COMPILE_CONTINUE;
  }
  return 0;
}

static int compile_stage_explain_expand(CompileContext *ctx) {
  char path[1024];
  FILE *out;
  if (!ctx->options->explain_json || !ctx->options->output_filename ||
      ctx->options->expand_mode ||
      snprintf(path, sizeof(path), "%s.expand",
               ctx->options->output_filename) >= (int)sizeof(path)) {
    return COMPILE_CONTINUE;
  }
  out = fopen(path, "wb");
  if (!out) {
    return COMPILE_CONTINUE;
  }
  ast_print_set_notes(ownership_note, ownership_block_end_note);
  ast_print_set_filter(expand_keep_declaration, ctx->input_filename);
  ast_print_set_line_tags(1);
  ast_print_program(out, ctx->program, expand_annotate, ctx->type_checker);
  ast_print_set_line_tags(0);
  ast_print_set_filter(NULL, NULL);
  ast_print_set_notes(NULL, NULL);
  fclose(out);
  ir_explain_set_expanded(read_file(path));
  remove(path);
  return COMPILE_CONTINUE;
}

static int compile_stage_expand_passes(CompileContext *ctx) {
  if (!ctx->expand_after_passes) {
    return COMPILE_CONTINUE;
  }
  meta_stage_print_captured(stdout);
  return 0;
}

typedef struct {
  const char **names;
  size_t *owners;
  size_t slots;
} TestNameTable;

static FunctionDeclaration *program_test_function(ASTNode *decl) {
  FunctionDeclaration *fd =
      decl && decl->type == AST_FUNCTION_DECLARATION && decl->data
          ? (FunctionDeclaration *)decl->data
          : NULL;
  return fd && fd->is_test ? fd : NULL;
}

static size_t test_name_find(const TestNameTable *table, const char *name) {
  size_t at = mettle_fnv1a_hash(name) & (table->slots - 1);
  while (table->names[at]) {
    if (strcmp(table->names[at], name) == 0) {
      return at;
    }
    at = (at + 1) & (table->slots - 1);
  }
  return at;
}

static void test_names_mark(const ASTNode *node, const TestNameTable *table,
                            unsigned char *keep, int *grew) {
  const char *name = NULL;
  if (!node) {
    return;
  }
  if (node->type == AST_FUNCTION_CALL && node->data &&
      !((const CallExpression *)node->data)->object) {
    name = ((const CallExpression *)node->data)->function_name;
  } else if (node->type == AST_IDENTIFIER && node->data) {
    name = ((const Identifier *)node->data)->name;
  }
  if (name) {
    size_t at = test_name_find(table, name);
    if (table->names[at] && !keep[table->owners[at]]) {
      keep[table->owners[at]] = 1;
      *grew = 1;
    }
  }
  for (size_t c = 0; c < node->child_count; c++) {
    test_names_mark(node->children[c], table, keep, grew);
  }
}

static unsigned char *program_tests_called(Program *prog_data) {
  size_t count = prog_data->declaration_count;
  unsigned char *keep = (unsigned char *)calloc(count ? count : 1, 1);
  unsigned char *walked = (unsigned char *)calloc(count ? count : 1, 1);
  TestNameTable table = {NULL, NULL, 16};
  size_t tests = 0;
  int grew = 1;
  if (!keep || !walked) {
    free(keep);
    free(walked);
    return NULL;
  }
  for (size_t i = 0; i < count; i++) {
    FunctionDeclaration *fd = program_test_function(prog_data->declarations[i]);
    keep[i] = fd ? 0 : 1;
    tests += fd && fd->name ? 1 : 0;
  }
  while (table.slots < tests * 2) {
    table.slots *= 2;
  }
  table.names = (const char **)calloc(table.slots, sizeof(char *));
  table.owners = (size_t *)calloc(table.slots, sizeof(size_t));
  if (!table.names || !table.owners) {
    free(table.names);
    free(table.owners);
    free(walked);
    for (size_t i = 0; i < count; i++) {
      keep[i] = 1;
    }
    return keep;
  }
  for (size_t i = 0; i < count; i++) {
    FunctionDeclaration *fd = program_test_function(prog_data->declarations[i]);
    if (fd && fd->name) {
      size_t at = test_name_find(&table, fd->name);
      table.names[at] = fd->name;
      table.owners[at] = i;
    }
  }
  while (tests && grew) {
    grew = 0;
    for (size_t i = 0; i < count; i++) {
      if (keep[i] && !walked[i]) {
        walked[i] = 1;
        test_names_mark(prog_data->declarations[i], &table, keep, &grew);
      }
    }
  }
  free(table.names);
  free(table.owners);
  free(walked);
  return keep;
}

static int compile_stage_drop_tests(CompileContext *ctx) {
  Program *prog_data = NULL;
  unsigned char *keep = NULL;
  size_t kept = 0;
  size_t i = 0;
  if (ctx->options->test_mode) {
    return COMPILE_CONTINUE;
  }
  prog_data = (Program *)ctx->program->data;
  if (!prog_data) {
    return COMPILE_CONTINUE;
  }
  keep = program_tests_called(prog_data);
  for (i = 0; i < prog_data->declaration_count; i++) {
    ASTNode *decl = prog_data->declarations[i];
    FunctionDeclaration *fd = program_test_function(decl);
    if (fd && keep && keep[i]) {
      fd->is_test = 0;
      fd->kept_test = 1;
    }
    if (fd && fd->is_test) {
      size_t child_kept = 0;
      for (size_t c = 0; c < ctx->program->child_count; c++) {
        if (ctx->program->children[c] == decl) {
          continue;
        }
        ctx->program->children[child_kept++] = ctx->program->children[c];
      }
      ctx->program->child_count = child_kept;
      ast_destroy_node(decl);
      continue;
    }
    prog_data->declarations[kept++] = decl;
  }
  prog_data->declaration_count = kept;
  free(keep);
  return COMPILE_CONTINUE;
}

static int compile_stage_lowering_modes(CompileContext *ctx) {
  CompilerOptions *options = ctx->options;
  if (options->explain && !options->optimize) {
    fprintf(stderr,
            "note: --explain without -O/--release reports only what does not "
            "depend on the optimizer: the types proven, the effects held, the "
            "rules run, the checks a declared type deleted, and the beliefs "
            "the build rested on\n");
  }
  if (program_declares_machine_rule(ctx->program)) {
    ctx->machine_rules_pending = 1;
    ir_machine_set_collect(1);
    if (!options->explain) {
      ir_explain_set_quiet(1);
      options->explain = 1;
      ctx->explain_forced_for_rules = 1;
    }
  }
  ir_lowering_set_explain(options->explain && options->optimize &&
                          !options->emit_ptx && !options->emit_spirv &&
                          !options->emit_metal);
  ir_lowering_set_refinement_checks(
      options->check_proofs || options->test_mode ||
      options->trace_function != NULL || ir_verify_enabled());
  ir_lowering_set_task_checks(options->check_tasks);
  ir_lowering_set_live(options->live);
  ir_lowering_set_overflow_checks(options->check_overflow);
  int bounds_checks = !options->no_bounds_checks && !options->emit_ptx &&
                      !options->emit_spirv && !options->emit_metal &&
                      !mtlc_target()->freestanding && !compile_targets_riscv();
  ir_lowering_set_bounds_checks(bounds_checks);
  g_compile_drop_proven_bounds =
      bounds_checks && options->release && !options->safe;
  g_compile_explore = options->explore;
  g_compile_search = options->check_mode;
  ir_lowering_set_assume_no_signed_overflow(options->assume_no_signed_overflow);
  ir_explain_safety_set_collect(options->explain && options->optimize,
                                ctx->input_filename);
  return COMPILE_CONTINUE;
}

static int compile_stage_lower_ir(CompileContext *ctx) {
  CompilerOptions *options = ctx->options;
  int emit_runtime_checks =
      compile_targets_riscv()
          ? (!options->release || options->safe)
          : (options->release || options->emit_ptx || options->emit_spirv ||
             options->emit_metal || mtlc_target()->freestanding)
                ? 0
                : 1;
  int ir_ok = 0;
  ctx->emit_safety_checks = options->safe && !options->emit_ptx &&
                            !options->emit_spirv && !options->emit_metal &&
                            (!compile_targets_riscv() ||
                             compile_riscv_safe_map(options));
  compiler_set_phase(PROFILE_PHASE_IR_LOWERING);
  ctx->phase_start = compiler_profile_begin(&ctx->profile);
  g_memory_analysis_ms = 0.0;
  ir_ok = compile_lower_to_ir(ctx->program, ctx->type_checker,
                              ctx->symbol_table, emit_runtime_checks,
                              ctx->emit_safety_checks,
                              !options->emit_ptx && !options->emit_spirv &&
                                  !options->emit_metal,
                              &ctx->ir_program, &ctx->ir_error_message);
  compiler_profile_add(&ctx->profile, PROFILE_PHASE_IR_LOWERING,
                       ctx->phase_start);
  if (ctx->profile.enabled) {
    ctx->profile.phases_ms[PROFILE_PHASE_IR_LOWERING] -= g_memory_analysis_ms;
    ctx->profile.phases_ms[PROFILE_PHASE_MEMORY_ANALYSIS] +=
        g_memory_analysis_ms;
  }
  if (g_theorem_status >= 0) {
    return g_theorem_status;
  }
  if (ir_ok) {
    ownership_publish_explain();
  }
  return ir_ok ? COMPILE_CONTINUE : 1;
}

static int compile_device_flag(const char *argument) {
  static const char *const exact[] = {"-O",        "-O1",          "-O2",
                                      "-O3",       "--release",    "--gpu-checks",
                                      "--no-gpu-line-tables",      NULL};
  static const char *const prefixes[] = {"--gpu-arch=", "--ptx-version=",
                                         "--gpu-tensor-tuple-budget=",
                                         "--stdlib=", NULL};
  for (size_t i = 0; exact[i]; i++) {
    if (strcmp(argument, exact[i]) == 0) {
      return 1;
    }
  }
  for (size_t i = 0; prefixes[i]; i++) {
    if (strncmp(argument, prefixes[i], strlen(prefixes[i])) == 0) {
      return 1;
    }
  }
  return strncmp(argument, "-I", 2) == 0 && argument[2] != '\0';
}

static size_t compile_device_flags(const char **out, size_t used) {
  for (int i = 1; i < g_compiler_argc; i++) {
    const char *argument = g_compiler_argv[i];
    if ((strcmp(argument, "--stdlib") == 0 || strcmp(argument, "-I") == 0) &&
        i + 1 < g_compiler_argc) {
      out[used++] = argument;
      out[used++] = g_compiler_argv[++i];
    } else if (compile_device_flag(argument)) {
      out[used++] = argument;
    }
  }
  return used;
}

static int compile_argv_has_prefix(const char *prefix) {
  for (int i = 1; i < g_compiler_argc; i++) {
    if (strncmp(g_compiler_argv[i], prefix, strlen(prefix)) == 0) {
      return 1;
    }
  }
  return 0;
}

static int compile_target_is_build_host(void) {
  return mtlc_target()->os == mtlc_target_host_os() &&
         mtlc_target()->arch == mtlc_target_host_arch();
}

static void compile_device_failure(const char *stem, char *message,
                                   size_t size) {
  static const char *const LEADS[] = {"Metal emission failed: ",
                                      "PTX emission failed: ", "]: ",
                                      "Error: ", "error: "};
  char path[4200];
  char line[1024];
  FILE *in = NULL;
  snprintf(message, size, "the device compile failed");
  snprintf(path, sizeof(path), "%s.err", stem);
  in = fopen(path, "r");
  while (in && fgets(line, sizeof(line), in)) {
    const char *text = line;
    size_t length = 0;
    if (!strstr(line, "rror")) {
      continue;
    }
    for (size_t i = 0; i < sizeof(LEADS) / sizeof(LEADS[0]); i++) {
      const char *found = strstr(text, LEADS[i]);
      if (found) {
        text = found + strlen(LEADS[i]);
        break;
      }
    }
    while (text[length] && text[length] != '\r' && text[length] != '\n') {
      length++;
    }
    snprintf(message, size, "%.*s", (int)length, text);
    break;
  }
  if (in) {
    fclose(in);
  }
  remove(path);
}

static const char *g_device_child_tier = NULL;

static int compile_next_tier(const char **cursor, char *tier, size_t size) {
  const char *start = *cursor;
  size_t length = 0;
  while (start && *start == ',') start++;
  if (!start || !*start) return 0;
  while (start[length] && start[length] != ',') length++;
  snprintf(tier, size, "--gpu-arch=%.*s", (int)(length < 48 ? length : 48),
           start);
  *cursor = start + length;
  return 1;
}

static char *compile_device_child(CompileContext *ctx, int metal, int report,
                                  int report_only) {
  const CompilerOptions *options = ctx->options;
  const char *kind = metal ? "metal" : "ptx";
  const char **argv_list = NULL;
  char path[4096];
  char stem[4096];
  char fragment[4200];
  char *self = get_executable_path(g_compiler_argc ? g_compiler_argv[0] : NULL);
  char *image = NULL;
  size_t used = 0;
  int status = 0;
  snprintf(path, sizeof(path), "%s.%s-kernels.%s", ctx->output_filename, kind,
           kind);
  snprintf(stem, sizeof(stem), "%s.%s-kernels.fragment", ctx->output_filename,
           kind);
  snprintf(fragment, sizeof(fragment), "--explain-fragment=%s", stem);
  argv_list = calloc((size_t)g_compiler_argc + 12u, sizeof(*argv_list));
  if (!self || !argv_list) {
    free(self);
    free(argv_list);
    return NULL;
  }
  argv_list[used++] = self;
  argv_list[used++] = metal ? "--emit-metal" : "--emit-ptx";
  argv_list[used++] = "--device-image";
  used = compile_device_flags(argv_list, used);
  if (options->release && !compile_argv_has_prefix("--release")) {
    argv_list[used++] = "--release";
  }
  if (!metal && g_device_child_tier) {
    argv_list[used++] = g_device_child_tier;
    argv_list[used++] = "--gpu-tier";
  } else if (!metal && !compile_target_is_build_host() &&
             !compile_argv_has_prefix("--gpu-arch=")) {
    argv_list[used++] = "--gpu-arch=gb10";
  }
  if (report) {
    argv_list[used++] = fragment;
  }
  if (report_only) {
    argv_list[used++] = "--device-report-only";
  }
  argv_list[used++] = ctx->input_filename;
  argv_list[used++] = "-o";
  argv_list[used++] = path;
  status = mettle_run_process(self, argv_list);
  if (status == 0) {
    image = read_file(path);
  }
  remove(path);
  if (report && status == 0) {
    ir_explain_device_child(stem, metal ? "Metal" : "PTX", NULL);
  } else if (report_only) {
    char message[600];
    compile_device_failure(stem, message, sizeof(message));
    ir_explain_device_child(stem, metal ? "Metal" : "PTX", message);
  }
  free(self);
  free(argv_list);
  return image;
}

static void compile_report_kernels(CompileContext *ctx, int metal) {
  free(compile_device_child(ctx, metal, 1, 1));
  if (ctx->options->gpu_provider == 0) {
    free(compile_device_child(ctx, !metal, 1, 1));
  }
}

static int compile_host_has_code(const IRProgram *program, const char *input) {
  const char *base = input;
  for (const char *p = input; p && *p; p++) {
    if (*p == '/' || *p == '\\') {
      base = p + 1;
    }
  }
  for (size_t i = 0; program && i < program->function_count; i++) {
    const IRFunction *function = program->functions[i];
    const char *file = function ? function->location.filename : NULL;
    const char *file_base = file;
    for (const char *p = file; p && *p; p++) {
      if (*p == '/' || *p == '\\') {
        file_base = p + 1;
      }
    }
    if (function && function->instruction_count > 0 && file_base && base &&
        strcmp(file_base, base) == 0) {
      return 1;
    }
  }
  return 0;
}

static int compile_drop_kernels_for_report(CompileContext *ctx,
                                           const char *register_name) {
  if (!ir_program_embed_device_image(ctx->ir_program, NULL, 0, NULL,
                                     register_name)) {
    return 1;
  }
  ir_explain_set_host_empty(
      !compile_host_has_code(ctx->ir_program, ctx->input_filename));
  return COMPILE_CONTINUE;
}

static int compile_stage_embed_kernels(CompileContext *ctx) {
  const CompilerOptions *options = ctx->options;
  const char *register_name = "mtlc_gpu_register_module";
  int metal = options->gpu_provider == 2 ||
              (options->gpu_provider == 0 && host_target_is_macho());
  int report = options->explain && options->optimize;
  int view = options->explain_view || options->explain_view_text;
  char *image = NULL;
  int embedded = 0;
  if (options->emit_ptx || options->emit_spirv || options->emit_metal ||
      options->test_mode || !ir_program_defines_kernels(ctx->ir_program)) {
    return COMPILE_CONTINUE;
  }
  if (!options->building_executable) {
    if (!view) {
      return COMPILE_CONTINUE;
    }
    compile_report_kernels(ctx, metal);
    return compile_drop_kernels_for_report(ctx, register_name);
  }
  if (!ir_program_can_register_device_image(ctx->ir_program, register_name)) {
    if (report) {
      free(compile_device_child(ctx, metal, 1, 1));
    }
    return ir_program_embed_device_image(ctx->ir_program, NULL, 0, NULL,
                                         register_name)
               ? COMPILE_CONTINUE
               : 1;
  }
  if (!metal) {
    const char *cursor = options->gpu_tiers;
    char tier[64];
    size_t size = 0;
    int built = 0;
    for (;;) {
      char *one = NULL;
      char *grown = NULL;
      size_t length = 0;
      if (options->gpu_tiers
              ? !compile_next_tier(&cursor, tier, sizeof(tier))
              : built) {
        break;
      }
      g_device_child_tier = options->gpu_tiers ? tier : NULL;
      one = compile_device_child(ctx, 0, report && !built, 0);
      g_device_child_tier = NULL;
      built++;
      length = one ? strlen(one) : 0;
      grown = one ? realloc(image, size + length + 2) : NULL;
      if (!grown) {
        free(one);
        free(image);
        image = NULL;
        break;
      }
      image = grown;
      memcpy(image + size, one, length + 1);
      size += length + 1;
      image[size] = '\0';
      free(one);
    }
    if (!image) {
      fprintf(stderr, "error: the kernels in %s did not compile for the GPU\n",
              ctx->input_filename);
      return 1;
    }
    embedded = ir_program_embed_device_image(
        ctx->ir_program, image, size,
        mtlc_type_array(mtlc_type_scalar(MTLC_TYPE_UINT8), size + 1),
        register_name);
    free(image);
    if (!embedded) {
      fprintf(stderr, "Error: could not build the kernels into the program\n");
      return 1;
    }
    return COMPILE_CONTINUE;
  }
  image = compile_device_child(ctx, metal, report, 0);
  if (!image) {
    fprintf(stderr, "error: the kernels in %s did not compile for the GPU\n",
            ctx->input_filename);
    return 1;
  }
  embedded = ir_program_embed_device_image(
      ctx->ir_program, image, strlen(image),
      mtlc_type_array(mtlc_type_scalar(MTLC_TYPE_UINT8), strlen(image) + 1),
      register_name);
  free(image);
  if (!embedded) {
    fprintf(stderr, "Error: could not build the kernels into the program\n");
    return 1;
  }
  return COMPILE_CONTINUE;
}

static int compile_stage_swap_check(CompileContext *ctx) {
  CompilerOptions *options = ctx->options;
  if (!options->swap_check_mode) {
    return COMPILE_CONTINUE;
  }
  if (!options->swap_old_name || !options->swap_new_name) {
    fprintf(stderr, "swap-check needs both functions: --old <fn> --new <fn>\n");
    return 1;
  }
  return compile_run_swap_check(ctx->ir_program, options->swap_old_name,
                                options->swap_new_name);
}

static int compile_stage_effects(CompileContext *ctx) {
  int stage = compile_run_effects(ctx->ir_program, ctx->type_checker,
                                  ctx->options, ctx->error_reporter,
                                  &ctx->effect_results);
  if (stage == 1) {
    return COMPILE_CONTINUE;
  }
  return stage == 0 ? 1 : 0;
}

static int compile_stage_twins(CompileContext *ctx) {
  IRTwinStats twin_stats;
  if (!ir_program_has_twins(ctx->ir_program) && !ctx->options->report_twins) {
    return COMPILE_CONTINUE;
  }
  if (!ir_twins_check(ctx->ir_program, ctx->error_reporter,
                      ctx->options->report_twins ? stdout : NULL, "as written",
                      &twin_stats)) {
    error_reporter_print_errors(ctx->error_reporter);
    return 1;
  }
  if (error_reporter_has_errors(ctx->error_reporter)) {
    error_reporter_print_errors(ctx->error_reporter);
  }
  if (ir_verify_enabled()) {
    ctx->twin_snapshots = ir_twins_capture(ctx->ir_program);
  }
  return COMPILE_CONTINUE;
}

static int compile_stage_purity(CompileContext *ctx) {
  IRPurityStats purity_stats;
  if (!ir_purity_check_contracts(ctx->ir_program, ctx->error_reporter,
                                 &purity_stats)) {
    error_reporter_print_errors(ctx->error_reporter);
    return 1;
  }
  return COMPILE_CONTINUE;
}

static int compile_stage_rules(CompileContext *ctx) {
  if (!compile_run_rules(ctx->ir_program, ctx->type_checker, ctx->options,
                         ctx->error_reporter, ctx->program,
                         ctx->input_filename, ctx->effect_results,
                         &ctx->machine_rules_pending)) {
    return 1;
  }
  return COMPILE_CONTINUE;
}

static int compile_stage_instrument_program(CompileContext *ctx) {
  size_t trace_sites = 0;
  mettle_compiler_ctx_set_ir_program(ctx->ir_program);
  ctx->options->main_wants_argc_argv = ctx->ir_program->main_wants_argc_argv;
  if (ctx->options->pgo) {
    ir_pgo_profile_program(ctx->ir_program);
    ir_pgo_print_summary();
  }
  if (ctx->options->record_trace &&
      !ir_trace_record_instrument(ctx->ir_program, &trace_sites)) {
    mettle_compiler_ice_report("Trace recording instrumentation failed", NULL);
    return 1;
  }
  if (ctx->options->leaks &&
      !ir_leak_record_instrument(ctx->ir_program, NULL)) {
    return 1;
  }
  return COMPILE_CONTINUE;
}

static int compile_stage_machine(CompileContext *ctx) {
  MachineDesc desc;
  char error[256];
  SourceLocation where;
  if (ctx->options->isa_verb) {
    char *self_path = get_executable_path(NULL);
    int status = isa_command_run(ctx->options->isa_verb, ctx->options->isa_argc,
                                 ctx->options->isa_argv, ctx->program,
                                 ctx->ir_program, ctx->input_filename,
                                 self_path ? self_path : "mettle");
    free(self_path);
    return status;
  }
  if (!ctx->options->machine_mode && !ctx->options->emulate_mode) {
    return COMPILE_CONTINUE;
  }
  if (!machine_desc_read(ctx->program, &desc, error, sizeof(error), &where)) {
    if (where.line) {
      error_reporter_add_error(ctx->error_reporter, ERROR_SEMANTIC, where,
                               error);
      error_reporter_set_last_code(ctx->error_reporter, "N0001");
      error_reporter_print_errors(ctx->error_reporter);
    } else {
      fprintf(stderr, "error[N0001]: %s\n", error);
    }
    return 1;
  }
  if (ctx->options->machine_mode) {
    machine_desc_print(stdout, &desc);
    return 0;
  }
  return machine_emulate(&desc, ctx->program, ctx->ir_program);
}

static int compile_stage_trace_rules(CompileContext *ctx) {
  CompilerOptions *options = ctx->options;
  size_t events = 0;
  size_t dropped = 0;
  int verdict = 0;
  if (!options->check_trace_path) {
    return COMPILE_CONTINUE;
  }
  if (!ir_program_has_rules_of(ctx->ir_program, IR_RULE_OVER_TRACE)) {
    fprintf(stderr,
            "Error: '%s' declares no `@rule fn f(t: Trace) -> Verdict`, so "
            "there is nothing to hold a recorded run to\n",
            ctx->input_filename);
    return 1;
  }
  if (!trace_file_load(options->check_trace_path, &events, &dropped)) {
    return 1;
  }
  g_trace_rule_context.program = ctx->ir_program;
  g_trace_rule_context.type_checker = ctx->type_checker;
  g_trace_rule_context.reporter = ctx->error_reporter;
  g_trace_rule_context.filename = ctx->input_filename;
  g_trace_rule_context.report = options->report_rules ? stdout : NULL;
  g_trace_rule_context.budget =
      options->rule_budget_set ? options->rule_budget : 0;
  printf("trace: %zu events from '%s'%s\n", events, options->check_trace_path,
         dropped ? ", and the run said it dropped some" : "");
  verdict = compile_run_trace_rules(&g_trace_rule_context, NULL) ? 0 : 1;
  ir_trace_reset();
  return verdict;
}

static int compile_stage_comptime(CompileContext *ctx) {
  if (!ctx->options->test_mode && !ctx->options->trace_function) {
    return COMPILE_CONTINUE;
  }
  ctx->options->trace_rule_checker = ctx->type_checker;
  return compile_run_comptime(ctx->ir_program, ctx->program, ctx->options,
                              ctx->error_reporter, ctx->input_filename,
                              ctx->source);
}

static int compile_sweep_dead_functions(CompileContext *ctx);

static int compile_stage_safety(CompileContext *ctx) {
  IRSafetyStats safety_stats = {0};
  if ((ctx->options->native_heap || compile_targets_riscv()) &&
      !ir_program_route_to_heap(ctx->ir_program, compile_targets_riscv())) {
    fprintf(stderr, "Error: Failed to route allocation to the native heap\n");
    return 1;
  }
  if (!ctx->emit_safety_checks) {
    return COMPILE_CONTINUE;
  }
  if (ctx->options->optimize && !compile_targets_riscv() &&
      !compile_sweep_dead_functions(ctx)) {
    return 1;
  }
  if (!ir_safety_register_allocations(ctx->ir_program)) {
    fprintf(stderr, "Error: Failed to instrument allocations for --safe\n");
    return 1;
  }
  if (ctx->options->optimize && !compile_targets_riscv() &&
      (!ir_safety_analyze_origins(ctx->ir_program) ||
       !ir_optimize_safety_analysis(
           ctx->ir_program,
           compiler_options_use_profile_runtime(ctx->options)))) {
    mettle_compiler_ice_report("Safety analysis failed", NULL);
    return 1;
  }
  ir_explain_safety_set_collect(ctx->options->explain && ctx->options->optimize,
                                ctx->input_filename);
  if (!ir_safety_resolve_program(ctx->ir_program, &safety_stats)) {
    mettle_compiler_ice_report("Safety check resolution failed", NULL);
    return 1;
  }
  ir_explain_safety_totals(safety_stats.emitted, safety_stats.proved,
                           safety_stats.hoisted, safety_stats.spanned,
                           safety_stats.exempt, safety_stats.extent_tests,
                           safety_stats.region_calls);
  return COMPILE_CONTINUE;
}

static void compile_cycles_build(const CompilerOptions *options, char *out,
                                 size_t out_size) {
  snprintf(out, out_size, "%s %s", mtlc_target()->triple,
           options->release    ? "release"
           : options->optimize ? "optimized"
                               : "debug");
}

static const char *compile_cycles_refusal(const CompilerOptions *options) {
  const MtlcTarget *target = mtlc_target();
  if (options->block_cycles_path) {
    return "--measure-cycles takes a measurement and --block-cycles uses one; "
           "give one of them";
  }
  if (compile_targets_riscv()) {
    return compile_targets_bare_runtime() && !options->board
               ? "--measure-cycles prints on the board's console; add --board "
                 "<name>"
               : NULL;
  }
  if (target->arch != MTLC_TARGET_ARCH_X86_64) {
    return "--measure-cycles reads the CPU's cycle counter, which a program on "
           "this target cannot read";
  }
  return target->os == MTLC_TARGET_OS_WINDOWS ||
                 target->os == MTLC_TARGET_OS_LINUX ||
                 target->os == MTLC_TARGET_OS_MACOS
             ? NULL
             : "--measure-cycles prints what it measured, and this target has "
               "no console of its own";
}

static int compile_measure_cycles(CompileContext *ctx) {
  char build[128];
  char error[512];
  size_t blocks = 0;
  const char *refusal = compile_cycles_refusal(ctx->options);
  error[0] = '\0';
  if (refusal) {
    fprintf(stderr, "Error: %s\n", refusal);
    return 1;
  }
  compile_cycles_build(ctx->options, build, sizeof(build));
  if (!ir_block_cycles_instrument(ctx->ir_program, build, &blocks, error,
                                  sizeof(error))) {
    fprintf(stderr, "Error: --measure-cycles: %s\n", error);
    return 1;
  }
  printf("Timing %zu blocks; run the program and save what it prints for "
         "--block-cycles\n",
         blocks);
  return COMPILE_CONTINUE;
}

static void compile_deadline_costs(const CompilerOptions *options,
                                   IRDeadlineCosts *costs) {
  const IROptCost *cost;
  const MtlcTargetDescription *machine = mtlc_target_current_description();
  compile_publish_optimizer_costs();
  cost = ir_opt_cost();
  memset(costs, 0, sizeof(*costs));
  costs->op = cost->op;
  costs->load = cost->load;
  costs->store = cost->store;
  costs->branch = cost->branch;
  costs->multiply = cost->multiply;
  costs->multiply_float = cost->multiply_float;
  costs->divide = cost->divide;
  costs->divide_float = cost->divide_float;
  costs->call = cost->call;
  costs->allocate = cost->allocate;
  costs->bus_masters = machine ? machine->bus_masters : 1;
  costs->bus_wait = machine ? machine->bus_wait : 0;
  costs->described = options->target_desc_path != NULL;
}

static int compile_stage_deadlines(CompileContext *ctx) {
  CompilerOptions *options = ctx->options;
  IRDeadlineStats deadline_stats;
  IRDeadlineCosts deadline_costs;
  int instrumented = 0;
  if (options->test_mode) {
    return COMPILE_CONTINUE;
  }
  if (options->measure_cycles) {
    return compile_measure_cycles(ctx);
  }
  compile_deadline_costs(options, &deadline_costs);
  if (options->block_cycles_path) {
    char build[128];
    char error[512];
    compile_cycles_build(options, build, sizeof(build));
    deadline_costs.measured_path = options->block_cycles_path;
    deadline_costs.measured = ir_block_cycles_load(
        options->block_cycles_path, build, error, sizeof(error));
    if (!deadline_costs.measured) {
      fprintf(stderr, "Error: --block-cycles: %s\n", error);
      return 1;
    }
  }
  instrumented = options->record_trace || options->check_overflow ||
                 options->check_tasks || options->check_effects ||
                 options->check_proofs || options->safe || ir_verify_enabled();
  if (ir_deadline_run(ctx->ir_program, ctx->error_reporter, &deadline_costs,
                      options->check_deadlines, instrumented,
                      options->report_deadlines ? stdout : NULL,
                      &deadline_stats)) {
    int stale = deadline_costs.measured && deadline_stats.declared > 0 &&
                ir_block_cycles_used(deadline_costs.measured) == 0;
    ir_block_cycles_free(deadline_costs.measured);
    if (stale) {
      fprintf(stderr,
              "Error: --block-cycles: no block in '%s' is in this program any "
              "more; measure again\n",
              options->block_cycles_path);
      return 1;
    }
    return COMPILE_CONTINUE;
  }
  ir_block_cycles_free(deadline_costs.measured);
  if (error_reporter_has_errors(ctx->error_reporter)) {
    error_reporter_print_errors(ctx->error_reporter);
  }
  return 1;
}

typedef enum {
  MTLC_BACKEND_DEVICE = 0,
  MTLC_BACKEND_HOST
} MtlcBackendFamily;

typedef struct {
  const char *name;
  MtlcBackendFamily family;
  int (*selected)(const CompilerOptions *options);
  int (*run)(CompileContext *ctx);
} MtlcBackend;

static int backend_ptx_selected(const CompilerOptions *options) {
  return options->emit_ptx;
}

static int compile_emit_ptx_tiers(CompileContext *ctx) {
  const char *cursor = ctx->options->gpu_tiers;
  const char *dot = strrchr(ctx->output_filename, '.');
  char *self = get_executable_path(g_compiler_argc ? g_compiler_argv[0] : NULL);
  const char **argv_list = calloc((size_t)g_compiler_argc + 12u, sizeof(*argv_list));
  char tier[64];
  char path[4200];
  int built = 0;
  int status = 0;
  if (!self || !argv_list) {
    free(self);
    free(argv_list);
    return 1;
  }
  if (dot && (strchr(dot, '/') || strchr(dot, '\\'))) {
    dot = NULL;
  }
  while (status == 0 && compile_next_tier(&cursor, tier, sizeof(tier))) {
    size_t used = 0;
    if (built) {
      size_t stem = dot ? (size_t)(dot - ctx->output_filename)
                        : strlen(ctx->output_filename);
      snprintf(path, sizeof(path), "%.*s.%s%s", (int)stem,
               ctx->output_filename, tier + 11, dot ? dot : "");
    } else {
      snprintf(path, sizeof(path), "%s", ctx->output_filename);
    }
    argv_list[used++] = self;
    argv_list[used++] = "--emit-ptx";
    argv_list[used++] = "--gpu-tier";
    used = compile_device_flags(argv_list, used);
    argv_list[used++] = tier;
    if (ctx->options->report_occupancy) {
      argv_list[used++] = "--report-occupancy";
    }
    argv_list[used++] = ctx->input_filename;
    argv_list[used++] = "-o";
    argv_list[used++] = path;
    argv_list[used] = NULL;
    status = mettle_run_process(self, argv_list);
    built++;
  }
  free(self);
  free(argv_list);
  if (!built) {
    fprintf(stderr, "Error: --gpu-tiers names no tier\n");
    return 1;
  }
  return status != 0;
}

static int backend_ptx_run(CompileContext *ctx) {
  if (ctx->options->gpu_tiers) {
    return compile_emit_ptx_tiers(ctx);
  }
  return compile_emit_ptx(ctx->ir_program, ctx->program, ctx->code_generator,
                          ctx->options, ctx->input_filename,
                          ctx->output_filename, &ctx->profile);
}

static int backend_spirv_selected(const CompilerOptions *options) {
  return options->emit_spirv;
}

static int backend_spirv_run(CompileContext *ctx) {
  return compile_emit_spirv(ctx->ir_program, ctx->program, ctx->code_generator,
                            ctx->options, ctx->output_filename, &ctx->profile);
}

static int backend_metal_selected(const CompilerOptions *options) {
  return options->emit_metal;
}

static int backend_metal_run(CompileContext *ctx) {
  return compile_emit_metal(ctx->ir_program, ctx->program, ctx->options,
                            ctx->input_filename, ctx->output_filename,
                            &ctx->profile);
}

static int backend_arm64_selected(const CompilerOptions *options) {
  return options->emit_arm64;
}

static int backend_arm64_run(CompileContext *ctx) {
  return compile_emit_arm64(ctx->ir_program, ctx->program, ctx->options,
                            ctx->output_filename);
}

static int compile_board_path(const CompilerOptions *options, char *path,
                              size_t capacity) {
  const char *stdlib_directory =
      options->stdlib_directory && options->stdlib_directory[0]
          ? options->stdlib_directory
          : "stdlib";
  size_t i;
  size_t start;
  if (board_name_is_file(options->board)) {
    return (size_t)snprintf(path, capacity, "%s", options->board) < capacity;
  }
  if ((size_t)snprintf(path, capacity, "%s/std/board/", stdlib_directory) >=
      capacity) {
    return 0;
  }
  start = strlen(path);
  if ((size_t)snprintf(path + start, capacity - start, "%s.mettle",
                       options->board) >= capacity - start) {
    return 0;
  }
  for (i = start; path[i]; i++) {
    if (path[i] == '-') {
      path[i] = '_';
    }
  }
  return 1;
}

static int compile_parse_board(const char *path, MtlcBoardDescription *board) {
  static char failed[1024];
  char *source = NULL;
  ErrorReporter *reporter = NULL;
  Lexer *lexer = NULL;
  Parser *parser = NULL;
  ASTNode *parsed = NULL;
  char error[512];
  int ok = 0;
  if (failed[0] && strcmp(failed, path) == 0) {
    return 0;
  }
  source = read_file(path);
  if (!source) {
    fprintf(stderr, "Error: could not read the board module '%s'\n", path);
    snprintf(failed, sizeof(failed), "%s", path);
    return 0;
  }
  reporter = error_reporter_create(path, source);
  lexer = lexer_create(source);
  parser = lexer && reporter
               ? parser_create_with_error_reporter(lexer, reporter)
               : NULL;
  parsed = parser ? parser_parse_program(parser) : NULL;
  if (!parsed || parser->had_error || error_reporter_has_errors(reporter)) {
    if (reporter) {
      error_reporter_print_errors(reporter);
    }
    fprintf(stderr, "Error: could not parse the board module '%s'\n", path);
  } else if (!board_desc_read(parsed, board, error, sizeof(error))) {
    fprintf(stderr, "Error: board module '%s': %s\n", path, error);
  } else {
    ok = 1;
  }
  if (parsed) {
    ast_destroy_node(parsed);
  }
  if (parser) {
    parser_destroy(parser);
  }
  if (lexer) {
    lexer_destroy(lexer);
  }
  if (reporter) {
    error_reporter_destroy(reporter);
  } else {
    free(source);
  }
  if (!ok) {
    snprintf(failed, sizeof(failed), "%s", path);
  }
  return ok;
}

static int compile_path_ends_with(const char *path, const char *suffix) {
  size_t length = path ? strlen(path) : 0;
  size_t tail = strlen(suffix);
  return length >= tail && strcmp(path + length - tail, suffix) == 0;
}

static int compile_board_container(const MtlcBoardDescription *board,
                                   const char *output, FlatLayout *layout) {
  if (!board_desc_is_uf2(board) && compile_path_ends_with(output, ".uf2")) {
    fprintf(stderr,
            "Error: '%s' names a UF2 file, but board '%s' has no UF2 family; "
            "write a .bin or .hex image instead\n",
            output, board->name);
    return 0;
  }
  memcpy(layout->header, board->header, sizeof(layout->header));
  layout->header_count = board->header_count;
  layout->has_entry_word = board->header_entry_word != MTLC_BOARD_DESC_NONE;
  layout->entry_word = (size_t)board->header_entry_word;
  layout->has_stack_word = board->header_stack_word != MTLC_BOARD_DESC_NONE;
  layout->stack_word = (size_t)board->header_stack_word;
  layout->has_read_base = board->read_base != MTLC_BOARD_DESC_NONE;
  layout->read_base = board->read_base;
  if (board_desc_is_uf2(board)) {
    layout->pad_multiple = FLAT_UF2_PAYLOAD_BYTES;
    layout->uf2_family = (uint32_t)board->uf2_family;
    if (compile_path_ends_with(output, ".uf2")) {
      layout->container = FLAT_CONTAINER_UF2;
    }
  }
  return 1;
}

static int compile_riscv_isa_text(const char *text, const char *what,
                                  RiscvIsa *isa) {
  char error[1024];
  int xlen = mtlc_target()->code_bits;
  if (!riscv_isa_parse_supported(text, isa, error, sizeof(error))) {
    fprintf(stderr, "Error: %s: %s\n", what, error);
    return 0;
  }
  if (isa->xlen != xlen) {
    fprintf(stderr, "Error: %s '%s' is RV%d, but the target %s is RV%d\n",
            what, text, isa->xlen, mtlc_target()->triple, xlen);
    return 0;
  }
  return 1;
}

static int compile_riscv_isa_max(const char *text, RiscvIsa *isa) {
  if (!riscv_isa_parse(text, isa) || isa->xlen != mtlc_target()->code_bits) {
    fprintf(stderr,
            "Error: the board's isa_max '%s' is not an RV%d ISA string\n",
            text, mtlc_target()->code_bits);
    return 0;
  }
  isa->extensions |= RISCV_EXT_ZICSR | RISCV_EXT_ZIFENCEI;
  return 1;
}

static int compile_riscv_abi_index(const char *abi) {
  static const char *const names[] = {"ilp32", "ilp32f", "ilp32d", "lp64",
                                      "lp64f", "lp64d",  "ilp32e", "lp64e"};
  int i;
  for (i = 0; i < (int)(sizeof(names) / sizeof(names[0])); i++) {
    if (strcmp(abi, names[i]) == 0) {
      return i;
    }
  }
  return -1;
}

static int compile_riscv_abi_width(const CompilerOptions *options, int i) {
  int xlen = mtlc_target()->code_bits;
  int abi_xlen = (i >= 3 && i <= 5) || i == 7 ? 64 : 32;
  if (i < 0) {
    fprintf(stderr,
            "Error: --abi %s is not a RISC-V calling convention; the names "
            "are ilp32, ilp32f, ilp32d, ilp32e, lp64, lp64f, lp64d and "
            "lp64e\n",
            options->abi);
    return 0;
  }
  if (abi_xlen != xlen) {
    fprintf(stderr,
            "Error: --abi %s is a calling convention of RV%d, and %s is "
            "RV%d; it takes %s\n",
            options->abi, abi_xlen, mtlc_target()->triple, xlen,
            xlen == 32 ? "ilp32, ilp32f or ilp32d, or ilp32e with E"
                       : "lp64, lp64f or lp64d, or lp64e with E");
    return 0;
  }
  return 1;
}

static int compile_riscv_abi_isa(const CompilerOptions *options, int i,
                                 unsigned flen, const RiscvIsa *isa) {
  int has_e = (isa->extensions & RISCV_EXT_E) != 0;
  int e_abi = i == 6 || i == 7;
  if (e_abi && !has_e) {
    fprintf(stderr, "Error: --abi %s is the calling convention of the E "
                    "base, and the instruction set has the I base; use an "
                    "%s ISA or --abi %s\n",
            options->abi, i == 6 ? "rv32e" : "rv64e",
            i == 6 ? "ilp32" : "lp64");
    return 0;
  }
  if (!e_abi && has_e) {
    fprintf(stderr, "Error: --abi %s: RV%dE has only the %s calling "
                    "convention, which passes no float in a register\n",
            options->abi, i >= 3 ? 64 : 32, i >= 3 ? "lp64e" : "ilp32e");
    return 0;
  }
  if ((flen && !(isa->extensions & RISCV_EXT_F)) ||
      (flen == 64 && !(isa->extensions & RISCV_EXT_D))) {
    fprintf(stderr,
            "Error: --abi %s passes floats in floating-point registers, and "
            "the instruction set has no %s extension; add it to --isa\n",
            options->abi, flen == 64 ? "D" : "F");
    return 0;
  }
  return 1;
}

static int compile_riscv_float_abi(const CompilerOptions *options,
                                   const RiscvIsa *isa) {
  static const unsigned flens[] = {0, 32, 64, 0, 32, 64, 0, 0};
  int i;
  mtlc_target_set_riscv_float_abi(0);
  if (!options->abi) {
    return 1;
  }
  i = compile_riscv_abi_index(options->abi);
  if (!compile_riscv_abi_width(options, i) ||
      !compile_riscv_abi_isa(options, i, flens[i], isa)) {
    return 0;
  }
  mtlc_target_set_riscv_float_abi(flens[i]);
  return 1;
}

static int compile_riscv_isa(const CompilerOptions *options,
                             const MtlcBoardDescription *board) {
  const char *board_text =
      board ? board_desc_isa_for(board, mtlc_target()->code_bits) : NULL;
  const char *max_text =
      board ? board_desc_isa_max_for(board, mtlc_target()->code_bits) : NULL;
  RiscvIsa board_isa;
  RiscvIsa max_isa;
  RiscvIsa isa;
  isa.xlen = mtlc_target()->code_bits;
  isa.extensions = RISCV_EXT_DEFAULT | RISCV_EXT_C;
  if (mtlc_target_is_riscv_linux(mtlc_target())) {
    isa.extensions |= RISCV_EXT_A;
  }
  if (board_text &&
      (!compile_riscv_isa_text(board_text, "the board's isa", &board_isa) ||
       !compile_riscv_isa_max(max_text, &max_isa))) {
    return 0;
  }
  if (options->isa) {
    if (!compile_riscv_isa_text(options->isa, "--isa", &isa)) {
      return 0;
    }
    if (board_text &&
        (isa.extensions & ~(max_isa.extensions | RISCV_EXT_E))) {
      fprintf(stderr,
              "Error: --isa %s names extensions board '%s' does not have; "
              "its isa is %s\n",
              options->isa, options->board, max_text);
      return 0;
    }
  } else if (board_text) {
    isa = board_isa;
  }
  if ((isa.extensions & RISCV_EXT_E) &&
      mtlc_target_is_riscv_linux(mtlc_target())) {
    fprintf(stderr, "Error: RV32E (16 registers) is for riscv32-none; "
                    "riscv32-linux needs the I base\n");
    return 0;
  }
  mtlc_target_set_riscv_extensions(isa.extensions);
  return compile_riscv_float_abi(options, &isa);
}

static int compile_riscv_layout(const CompilerOptions *options,
                                FlatLayout *layout) {
  MtlcBoardDescription board;
  char path[1024];
  memset(layout, 0, sizeof(*layout));
  layout->load_base = mtlc_target()->image_base;
  if (mtlc_target()->image_base_set && (layout->load_base & 3) != 0) {
    fprintf(stderr,
            "Error: --image-base 0x%llx is not a multiple of 4; a RISC-V "
            "image starts on a 4-byte boundary\n",
            (unsigned long long)layout->load_base);
    return 0;
  }
  layout->stack_check = options->stack_check;
  layout->stack_map = options->stack_map;
  if (compile_path_ends_with(options->flat_output, ".hex")) {
    layout->container = FLAT_CONTAINER_IHEX;
  }
  if (!options->board) {
    return compile_riscv_isa(options, NULL);
  }
  if (!compile_board_path(options, path, sizeof(path))) {
    fprintf(stderr, "Error: the path of board '%s' is too long\n",
            options->board);
    return 0;
  }
  if (!compile_parse_board(path, &board)) {
    return 0;
  }
  if (!board_desc_allows_width(&board, mtlc_target()->code_bits)) {
    fprintf(stderr,
            "Error: board '%s' does not run %s; its description lists the "
            "widths it does\n",
            options->board, mtlc_target()->triple);
    return 0;
  }
  if (!compile_riscv_isa(options, &board)) {
    return 0;
  }
  riscv_set_supervisor(board_desc_is_supervisor(&board));
  if (mtlc_target()->code_bits == 32 &&
      board.rv32_base != MTLC_BOARD_DESC_NONE) {
    board.ram_size -= board.rv32_base - board.ram_base;
    board.load_base = board.rv32_base;
    board.ram_base = board.rv32_base;
  }
  if (!mtlc_target()->image_base_set) {
    layout->load_base = board.load_base;
  } else if (board_desc_is_supervisor(&board)) {
    if (layout->load_base > board.ram_base &&
        layout->load_base - board.ram_base <
            board.ram_size - board.stack_size) {
      board.ram_size -= layout->load_base - board.ram_base;
    }
    board.ram_base = layout->load_base;
  }
  layout->has_ram = 1;
  layout->ram_base = board.ram_base;
  layout->ram_size = board.ram_size;
  layout->stack_size = board.stack_size;
  return compile_board_container(&board, options->flat_output, layout);
}

static int compile_riscv_library_extras(ASTNode *program,
                                        const CompilerOptions *options) {
  char error[512] = {0};
  if (options->building_executable) {
    return 0;
  }
  if (options->riscv_header_output &&
      !riscv_export_header(program, options->input_filename,
                           options->riscv_header_output, error,
                           sizeof(error))) {
    fprintf(stderr, "Error: --emit-header: %s\n", error);
    remove(options->riscv_header_output);
    return 1;
  }
  if (options->riscv_archive_output &&
      !riscv_export_archive(options->output_filename,
                            options->riscv_archive_output, error,
                            sizeof(error))) {
    fprintf(stderr, "Error: --emit-lib: %s\n", error);
    return 1;
  }
  return 0;
}

static int compile_riscv_library_isa(const CompilerOptions *options) {
  FlatLayout layout;
  if (mtlc_target_is_riscv_linux(mtlc_target()) || !options->board) {
    return compile_riscv_isa(options, NULL);
  }
  return compile_riscv_layout(options, &layout);
}

static int compile_riscv_soft_float(IRProgram *ir_program) {
  char error[256] = {0};
  unsigned long long extensions = mtlc_target_riscv_extensions();
  unsigned widths = IR_SOFT_FLOAT_F32 | IR_SOFT_FLOAT_F64;
  if (extensions & RISCV_EXT_F) {
    widths |= IR_SOFT_FLOAT_HARD32;
  }
  if (extensions & RISCV_EXT_D) {
    widths |= IR_SOFT_FLOAT_HARD64;
  }
  if ((extensions & RISCV_EXT_F) &&
      (extensions & (RISCV_EXT_ZFH | RISCV_EXT_ZFHMIN))) {
    widths |= IR_SOFT_FLOAT_HARD16;
  }
  if (extensions & RISCV_EXT_ZFINX) {
    widths |= IR_SOFT_FLOAT_HARD32;
  }
  if (extensions & RISCV_EXT_ZDINX) {
    widths |= IR_SOFT_FLOAT_HARD64;
  }
  if (extensions & RISCV_EXT_ZHINXMIN) {
    widths |= IR_SOFT_FLOAT_HARD16;
  }
  if ((extensions & RISCV_EXT_ZDINX) && mtlc_target()->code_bits == 32) {
    widths |= IR_SOFT_FLOAT_SOFT_WIDE;
  }
  if (g_compile_fenv) {
    widths |= IR_SOFT_FLOAT_FENV;
  }
  if (g_compile_fused_bits >= 32) {
    widths |= IR_SOFT_FLOAT_FUSED32;
  }
  if (g_compile_fused_bits == 64) {
    widths |= IR_SOFT_FLOAT_FUSED64;
  }
  if (g_compile_fenv &&
      !(extensions & (RISCV_EXT_F | RISCV_EXT_ZFINX)) != !g_compile_fenv_fcsr) {
    fprintf(stderr, "Error: std/fenv could not tell whether the target has "
                    "fcsr\n");
    return 0;
  }
  riscv_set_dynamic_round(g_compile_fenv);
  if (mtlc_target()->code_bits == 32) {
    widths |= IR_SOFT_FLOAT_WORD32;
  }
  if (!riscv_ir_float_not(ir_program)) {
    fprintf(stderr, "Error: RISC-V lowering failed: out of memory\n");
    return 0;
  }
  if (!riscv_ir_vector_calls(ir_program, mtlc_target()->code_bits)) {
    fprintf(stderr, "Error: RISC-V lowering failed: %s\n",
            riscv_ir_vector_error());
    return 0;
  }
  if (mtlc_target_riscv_float_abi() &&
      !riscv_abi_adapt(ir_program, mtlc_target()->code_bits, extensions,
                       mtlc_target_riscv_float_abi(), error, sizeof(error))) {
    fprintf(stderr, "Error: RISC-V lowering failed: %s\n", error);
    return 0;
  }
  if (!riscv_float_regs_note(ir_program, mtlc_target()->code_bits,
                             extensions)) {
    fprintf(stderr, "Error: RISC-V lowering failed: out of memory\n");
    return 0;
  }
  if (ir_soft_float_legalize(ir_program, widths, error, sizeof(error))) {
    return 1;
  }
  fprintf(stderr, "Error: RISC-V lowering failed: %s\n", error);
  return 0;
}

static int compile_riscv_wants_lines(const CompilerOptions *options) {
  return options->debug_mode || options->generate_debug_symbols ||
         options->generate_line_mapping;
}

static int compile_riscv_count_ops(IRProgram *ir_program,
                                   const CompilerOptions *options) {
  if (options->profile_runtime_ops &&
      !ir_profile_instrument_operation_counters(ir_program)) {
    fprintf(stderr, "Error: Failed to instrument IR operation counters for "
                    "runtime profiling\n");
    return 0;
  }
  return 1;
}

static int compile_emit_riscv_linux(IRProgram *ir_program, ASTNode *program,
                                    const CompilerOptions *options) {
  char riscv_error[2048] = {0};
  int library = !options->building_executable || options->shared_output;
  riscv_set_ecall_linux(1);
  if (options->elf_output) {
    fprintf(stderr,
            "Error: --emit-elf writes a bare-metal image as ELF, and %s "
            "already writes ELF: build the executable with --build -o "
            "<file>\n",
            mtlc_target()->triple);
    return 1;
  }
  if (options->flat_output) {
    fprintf(stderr,
            "Error: --emit-flat writes a bare-metal image, and %s is a hosted "
            "target; write an object with -o <file>.o, or an executable with "
            "--build\n",
            mtlc_target()->triple);
    return 1;
  }
  riscv_image_set(NULL, options->building_executable &&
                            compile_riscv_wants_lines(options));
  riscv_image_set_crash(compile_riscv_crash_report(options));
  riscv_image_set_stack_map(options->stack_map);
  if (options->crash_report_level &&
      strcmp(options->crash_report_level, "full") != 0) {
    fprintf(stderr,
            "Error: --crash-report=%s is for a board image (riscv32-none or "
            "riscv64-none with --board); %s has the full report\n",
            options->crash_report_level, mtlc_target()->triple);
    return 1;
  }
  if (library) {
    riscv_hosted_keep_runtime_apart(ir_program);
  }
  riscv_hosted_share_modules(
      ir_program, library || options->link_argument_count > 0
                      ? options->input_filename
                      : NULL);
  if (!library &&
      !riscv_hosted_thread_locals(
          ir_program, (const char *const *)options->link_arguments,
          options->link_argument_count)) {
    fprintf(stderr, "Error: RISC-V lowering failed: the thread start of "
                    "std/rt/linux_thread could not be given thread-local "
                    "storage\n");
    return 1;
  }
  if (options->safe && options->building_executable) {
    int threaded = 0;
    if (!riscv_hosted_reaches_thread(ir_program, &threaded)) {
      fprintf(stderr, "Error: RISC-V lowering failed: out of memory\n");
      return 1;
    }
    if (threaded) {
      fprintf(stderr,
              "Error: --safe on the %s target keeps one allocation map "
              "and one call stack for the whole program, and this program "
              "starts a thread; build it without --safe\n",
              mtlc_target()->triple);
      return 1;
    }
  }
  if (!ir_console_stream(ir_program) ||
      (!library && !riscv_hosted_lock_heap(ir_program)) ||
      !riscv_hosted_system_calls(ir_program, mtlc_target()->code_bits)) {
    fprintf(stderr, "Error: RISC-V lowering failed: out of memory\n");
    return 1;
  }
  if (options->optimize && options->link_argument_count == 0 &&
      !options->pie && !library && !options->export_dynamic &&
      !ir_prune_unreached(ir_program, riscv_ir_call_aliases,
                          riscv_ir_call_only_aliases, IR_PRUNE_UNREACHED)) {
    fprintf(stderr, "Error: RISC-V lowering failed: out of memory\n");
    return 1;
  }
  if (options->optimize && !compile_optimize_ir(ir_program, program, options)) {
    return 1;
  }
  if (!compile_riscv_count_ops(ir_program, options)) {
    return 1;
  }
  ir_program_drop_rewrite_rules(ir_program);
  if (options->dump_ir) {
    compile_dump_device_ir(ir_program, options->output_filename);
  }
  if (!compile_riscv_library_isa(options)) {
    return 1;
  }
  if (!library &&
      !riscv_hosted_c_names(ir_program, mtlc_target()->code_bits,
                            (const char *const *)options->link_arguments,
                            options->link_argument_count, riscv_error,
                            sizeof(riscv_error))) {
    fprintf(stderr, "Error: RISC-V link failed: %s\n", riscv_error);
    return 1;
  }
  if (!compile_riscv_soft_float(ir_program)) {
    return 1;
  }
  if (options->optimize &&
      !riscv_ir_zero_locals(ir_program, mtlc_target()->code_bits)) {
    fprintf(stderr, "Error: RISC-V lowering failed: out of memory\n");
    return 1;
  }
  if (!riscv_hosted_write_object(
          ir_program, options->output_filename, mtlc_target()->code_bits,
          library && !options->shared_output ? RISCV_HOSTED_SPLIT : library,
          options->pie, options->export_dynamic,
          options->link_arguments, options->link_argument_count, riscv_error,
          sizeof(riscv_error))) {
    fprintf(stderr, "Error: RISC-V lowering failed: %s\n",
            riscv_error[0] ? riscv_error : "unknown error");
    return 1;
  }
  return compile_riscv_library_extras(program, options);
}

static int compile_emit_riscv_flat(IRProgram *ir_program, ASTNode *program,
                                   const CompilerOptions *options,
                                   const FlatLayout *layout, const char *path,
                                   int optimize_ir) {
  char riscv_error[512] = {0};
  if (!ir_console_stream(ir_program)) {
    fprintf(stderr, "Error: RISC-V lowering failed: out of memory\n");
    return 0;
  }
  if (options->optimize &&
      !ir_prune_unreached(ir_program, riscv_ir_call_aliases,
                          riscv_ir_call_only_aliases,
                          IR_PRUNE_UNREACHED)) {
    fprintf(stderr, "Error: RISC-V lowering failed: out of memory\n");
    return 0;
  }
  if (optimize_ir && !compile_optimize_ir(ir_program, program, options)) {
    return 0;
  }
  if (!compile_riscv_count_ops(ir_program, options)) {
    return 0;
  }
  ir_program_drop_rewrite_rules(ir_program);
  if (options->dump_ir) {
    compile_dump_device_ir(ir_program, options->flat_output);
  }
  if (!compile_riscv_soft_float(ir_program)) {
    return 0;
  }
  if (options->optimize &&
      !riscv_ir_zero_locals(ir_program, mtlc_target()->code_bits)) {
    fprintf(stderr, "Error: RISC-V lowering failed: out of memory\n");
    return 0;
  }
  if (!riscv_ir_write_flat_layout(ir_program, path, layout,
                                  mtlc_target()->code_bits, riscv_error,
                                  sizeof(riscv_error))) {
    fprintf(stderr, "Error: RISC-V lowering failed: %s\n",
            riscv_error[0] ? riscv_error : "unknown error");
    return 0;
  }
  return 1;
}

#define COMPILE_RISCV_RIVALS 3

static int compile_riscv_rivals_wanted(const CompilerOptions *options) {
  return options->optimize && !options->riscv_rival && !options->dump_ir &&
         !options->explain && !options->annotate_asm &&
         !options->riscv_emit_profile_map &&
         rm_objective_from_name(options->objective) == RM_OBJECTIVE_SIZE &&
         !getenv("METTLE_RISCV_ONE_IMAGE");
}

#define COMPILE_RISCV_RIVAL_UNFINISHED 127

static int compile_riscv_rival_run(const char *path, const char *elf,
                                   int rival) {
  const char **argv;
  char *self = get_executable_path(g_compiler_argv[0]);
  int used = 0;
  int status = COMPILE_RISCV_RIVAL_UNFINISHED;
  int k;
  argv = (const char **)malloc(sizeof(*argv) * ((size_t)g_compiler_argc + 8u));
  if (self && argv) {
    argv[used++] = self;
    for (k = 1; k < g_compiler_argc; k++) {
      argv[used++] = g_compiler_argv[k];
    }
    argv[used++] = "--emit-flat";
    argv[used++] = path;
    if (elf) {
      argv[used++] = "--emit-elf";
      argv[used++] = elf;
    }
    argv[used++] = "--riscv-rival";
    argv[used++] = rival == 1 ? "default" : rival == 2 ? "plain" : "unthreaded";
    argv[used] = NULL;
    status = mettle_run_process(self, argv);
  }
  free(argv);
  free(self);
  return status;
}

static long compile_riscv_image_extent(const char *path) {
  FILE *f = fopen(path, "rb");
  unsigned char chunk[4096];
  long extent = 0;
  long at = 0;
  size_t got;
  if (!f) {
    return -1;
  }
  while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0) {
    size_t k;
    for (k = 0; k < got; k++) {
      extent = chunk[k] != 0 ? at + (long)k + 1 : extent;
    }
    at += (long)got;
  }
  fclose(f);
  return extent;
}

static void compile_riscv_rival_names(const CompilerOptions *options, int k,
                                      char *rival, char *rival_elf,
                                      size_t size) {
  snprintf(rival, size, "%s.rival%d", options->flat_output, k);
  rival_elf[0] = '\0';
  if (options->elf_output) {
    snprintf(rival_elf, size, "%s.rival%d", options->elf_output, k);
  }
}

static void compile_riscv_drop(const char *image, const char *elf) {
  if (image[0]) {
    remove(image);
  }
  if (elf[0]) {
    remove(elf);
  }
}

static int compile_riscv_take(const char *from, const char *to) {
  return !from[0] || rename(from, to) == 0 ||
         (remove(to) == 0 && rename(from, to) == 0);
}

static int compile_riscv_keep_smallest(const CompilerOptions *options) {
  const char *path = options->flat_output;
  char rival[4400];
  char rival_elf[4400];
  char winner[4400];
  char winner_elf[4400];
  long best = compile_riscv_image_extent(path);
  int k;
  winner[0] = '\0';
  winner_elf[0] = '\0';
  for (k = 1; k <= COMPILE_RISCV_RIVALS; k++) {
    long extent;
    int status;
    compile_riscv_rival_names(options, k, rival, rival_elf, sizeof(rival));
    status = compile_riscv_rival_run(rival, rival_elf[0] ? rival_elf : NULL,
                                     k);
    if (status >= COMPILE_RISCV_RIVAL_UNFINISHED) {
      fprintf(stderr,
              "Error: --objective size builds the image %d more ways and "
              "keeps the smallest, and build %d did not finish (status %d); "
              "the image kept would depend on that\n",
              COMPILE_RISCV_RIVALS, k, status);
      compile_riscv_drop(rival, rival_elf);
      compile_riscv_drop(winner, winner_elf);
      return 0;
    }
    extent = status == 0 ? compile_riscv_image_extent(rival) : -1;
    if (extent < 0 || (best >= 0 && extent >= best)) {
      compile_riscv_drop(rival, rival_elf);
      continue;
    }
    compile_riscv_drop(winner, winner_elf);
    best = extent;
    snprintf(winner, sizeof(winner), "%s", rival);
    snprintf(winner_elf, sizeof(winner_elf), "%s", rival_elf);
  }
  if (compile_riscv_take(winner, path) &&
      (!options->elf_output || compile_riscv_take(winner_elf,
                                                  options->elf_output))) {
    return 1;
  }
  fprintf(stderr, "Error: could not write '%s'\n", path);
  compile_riscv_drop(winner, winner_elf);
  return 0;
}

static int compile_emit_riscv_variant(IRProgram *ir_program, ASTNode *program,
                                      const CompilerOptions *options,
                                      const FlatLayout *layout) {
  CompilerOptions plain = *options;
  if (!options->riscv_rival) {
    return compile_emit_riscv_flat(ir_program, program, options, layout,
                                   options->flat_output, options->optimize);
  }
  plain.objective = NULL;
  rm_set_objective(RM_OBJECTIVE_BALANCED);
  rm_set_rival(options->riscv_rival != 1);
  return compile_emit_riscv_flat(ir_program, program, &plain, layout,
                                 options->flat_output,
                                 options->riscv_rival != 2);
}

static void compile_riscv_explain_flush(const CompilerOptions *options,
                                        int ok) {
  riscv_annotate_flush(ok);
  if (ok && options->explain && options->optimize) {
    riscv_explain_flush();
  }
  rv_facts_keep(0);
  rv_facts_clear();
}

static int compile_riscv_pgo(IRProgram *ir_program,
                             const CompilerOptions *options) {
  char error[512] = {0};
  if (options->pgo_gen && options->pgo_use) {
    fprintf(stderr, "Error: --pgo-gen and --pgo-use are mutually exclusive\n");
    return 0;
  }
  if (options->pgo_gen && compile_targets_bare_runtime() && !options->board) {
    fprintf(stderr,
            "Error: --pgo-gen on %s prints the counts on the board's "
            "console at exit; add --board <name> (qemu-virt for QEMU's virt "
            "machine)\n",
            mtlc_target()->triple);
    return 0;
  }
  if (compile_riscv_runtime_profile(options) &&
      compile_targets_bare_runtime() && !options->board) {
    fprintf(stderr,
            "Error: the runtime profile on %s prints on the board's console "
            "at exit; add --board <name> (qemu-virt for QEMU's virt machine "
            "and rvsim)\n",
            mtlc_target()->triple);
    return 0;
  }
  if (compile_riscv_runtime_profile(options)) {
    if (options->pgo_gen) {
      fprintf(stderr, "Error: --pgo-gen and the runtime profile both count "
                      "blocks on %s; build with one of them\n",
              mtlc_target()->triple);
      return 0;
    }
    if (!riscv_profile_instrument(ir_program, options->profile_blocks, error,
                                  sizeof(error))) {
      fprintf(stderr, "Error: Failed to instrument IR for the runtime "
                      "profile: %s\n",
              error);
      return 0;
    }
  }
  if (options->pgo_gen &&
      !riscv_pgo_instrument(ir_program, error, sizeof(error))) {
    fprintf(stderr, "Error: Failed to instrument IR for profile generation: "
                    "%s\n",
            error);
    return 0;
  }
  if (options->pgo_use &&
      !riscv_pgo_use(options->pgo_use, ir_program, error, sizeof(error))) {
    fputs(error, stderr);
    return 0;
  }
  return 1;
}

static int compile_board_core(const CompilerOptions *options) {
  MtlcBoardDescription board;
  char path[1024];
  int core;
  if (!options->board || !compile_board_path(options, path, sizeof(path)) ||
      !compile_parse_board(path, &board)) {
    return RISCV_CORE_GENERIC;
  }
  core = rm_core_from_name(board.core);
  return core < 0 ? RISCV_CORE_GENERIC : core;
}

static int compile_riscv_set_crash(const CompilerOptions *options) {
  static char map[4096];
  int report = compile_riscv_crash_report(options);
  int level = compile_riscv_crash_level(options);
  if (options->crash_report_level &&
      !compile_crash_level_named(options->crash_report_level)) {
    fprintf(stderr,
            "Error: --crash-report takes full, addresses or trap, not '%s'\n",
            options->crash_report_level);
    return 0;
  }
  if (level == 0) {
    return 0;
  }
  if (report && level == 2 && options->flat_output) {
    snprintf(map, sizeof(map), "%s.crash", options->flat_output);
  }
  riscv_image_set_crash(report && level != 3);
  riscv_image_set_crash_level(!report || level == 1, report && level == 3,
                              report && level == 2 && options->flat_output
                                  ? map
                                  : NULL);
  return 1;
}

static int compile_emit_riscv(IRProgram *ir_program, ASTNode *program,
                              const CompilerOptions *options) {
  FlatLayout layout;
  int ok;
  rm_set_objective(rm_objective_from_name(options->objective));
  rm_set_core(options->core ? rm_core_from_name(options->core)
                            : compile_board_core(options));
  rm_set_release(options->optimize);
  if (options->riscv_profile && !options->riscv_profile_map) {
    fprintf(stderr, "Error: --profile-use needs --profile-map <file>, the map "
                    "written by --emit-profile-map for the profiled build\n");
    return 1;
  }
  riscv_profile_set_map(options->riscv_emit_profile_map);
  riscv_profile_set_use(options->riscv_profile, options->riscv_profile_map);
  if (!compile_riscv_pgo(ir_program, options)) {
    return 1;
  }
  rv_facts_keep(options->explain && options->optimize);
  riscv_explain_set_build(options->board, options->safe);
  if (mtlc_target_is_riscv_linux(mtlc_target())) {
    ok = compile_emit_riscv_linux(ir_program, program, options);
    compile_riscv_explain_flush(options, ok == 0);
    return ok;
  }
  if (!options->flat_output && options->riscv_library) {
    ok = compile_emit_riscv_linux(ir_program, program, options);
    compile_riscv_explain_flush(options, ok == 0);
    return ok;
  }
  if (!options->flat_output) {
    fprintf(stderr,
            "Error: the %s target emits a flat image only; add --emit-flat "
            "<file> (and --board <name> or --image-base <addr>)\n",
            mtlc_target()->triple);
    return 1;
  }
  if (!compile_riscv_layout(options, &layout)) {
    return 1;
  }
  riscv_image_set(options->elf_output, compile_riscv_wants_lines(options));
  if (!compile_riscv_set_crash(options)) {
    return 1;
  }
  ok = compile_emit_riscv_variant(ir_program, program, options, &layout);
  if (ok && compile_riscv_rivals_wanted(options) &&
      !compile_riscv_keep_smallest(options)) {
    remove(options->flat_output);
    ok = 0;
  }
  compile_riscv_explain_flush(options, ok);
  if (!ok) {
    return 1;
  }
  if (options->explain_view || options->explain_view_text) {
    return 0;
  }
  fprintf(stderr, "Wrote %s '%s' at 0x%llx\n",
          layout.container == FLAT_CONTAINER_UF2    ? "UF2 file"
          : layout.container == FLAT_CONTAINER_IHEX ? "Intel HEX file"
                                                    : "flat image",
          options->flat_output, (unsigned long long)layout.load_base);
  if (options->elf_output) {
    fprintf(stderr, "Wrote ELF file '%s'\n", options->elf_output);
  }
  return 0;
}

static int backend_riscv_selected(const CompilerOptions *options) {
  (void)options;
  return compile_targets_riscv();
}

static int compile_has_regalloc_hook(const ASTNode *program) {
  const Program *data = program ? (const Program *)program->data : NULL;
  for (size_t i = 0; data && i < data->declaration_count; i++) {
    const ASTNode *decl = data->declarations[i];
    if (decl && decl->type == AST_FUNCTION_DECLARATION && decl->data &&
        ((const FunctionDeclaration *)decl->data)->meta_role ==
            META_ROLE_REGALLOC) {
      return 1;
    }
  }
  return 0;
}

static int compile_has_parallel_loop(const IRProgram *ir_program) {
  size_t prefix = strlen(IR_PARALLEL_MARKER_PREFIX);
  for (size_t f = 0; f < ir_program->function_count; f++) {
    const IRFunction *fn = ir_program->functions[f];
    for (size_t i = 0; fn && i < fn->instruction_count; i++) {
      const IRInstruction *in = &fn->instructions[i];
      if (in->op == IR_OP_NOP && in->text &&
          strncmp(in->text, IR_PARALLEL_MARKER_PREFIX, prefix) == 0) {
        return 1;
      }
    }
  }
  return 0;
}

static void compile_note_riscv_inert(const CompileContext *ctx) {
  int bare = mtlc_target()->os == MTLC_TARGET_OS_NONE;
  const struct {
    int on;
    const char *what;
    const char *why;
  } notes[] = {
      {bare && compile_has_parallel_loop(ctx->ir_program), "@parallel",
       "the loop runs on one thread"},
      {compile_has_regalloc_hook(ctx->program), "@regalloc",
       "the backend's own register allocator runs"},
  };
  for (size_t i = 0; i < sizeof(notes) / sizeof(notes[0]); i++) {
    if (notes[i].on) {
      fprintf(stderr, "Note: %s has no effect on %s yet: %s\n",
              notes[i].what, mtlc_target()->triple, notes[i].why);
    }
  }
}

static int compile_refuse_riscv_flags(const CompilerOptions *o) {
  int bare = mtlc_target()->os == MTLC_TARGET_OS_NONE;
  const struct {
    int on;
    const char *what;
    const char *why;
  } refusals[] = {
      {o->tracy, "--tracy",
       "it links the Tracy client, a C++ library, and Mettle builds no C++ "
       "for this target; --profile-runtime times each function instead"},
      {o->debug_hooks, "--debug-hooks",
       "the hooks talk to the debug adapter through the host runtime's named "
       "pipe, which this target's runtime does not have; debug with -g and "
       "gdb through QEMU or rvsim"},
      {o->linker_mode == LINKER_MODE_GCC, "--linker gcc",
       "Mettle's own RISC-V linker links every program for this target; "
       "drop --linker or pass --linker internal"},
      {o->linker_mode == LINKER_MODE_MSVC, "--linker msvc",
       "Mettle's own RISC-V linker links every program for this target; "
       "drop --linker or pass --linker internal"},
      {o->native_heap, "--native-heap",
       "it routes allocation through std/alloc on x86-64 and AArch64, and "
       "every allocation on this target already goes through the runtime's "
       "own heap"},
      {o->leaks, "--leaks",
       "the leak table is built for the x86-64 and AArch64 runtimes"},
      {o->check_deadlines, "--check-deadlines",
       "the RISC-V runtime keeps no deadline counter, so the check would "
       "never fire; --report-deadlines prints the proven cost of each path"},
      {o->check_tasks, "--check-tasks",
       "the RISC-V runtime has no check for a stack pointer handed to a "
       "task"},
      {bare && o->shared_output, "--shared",
       "a flat image has no loader to load a shared library"},
      {bare && o->export_dynamic, "--export-dynamic",
       "a flat image has no loader and no dynamic symbol table"},
      {bare && o->shared_library_count > 0, "-l",
       "a flat image has no loader to load a shared library"},
  };
  for (size_t i = 0; i < sizeof(refusals) / sizeof(refusals[0]); i++) {
    if (refusals[i].on) {
      fprintf(stderr, "Error: %s does not apply to %s: %s\n",
              refusals[i].what, mtlc_target()->triple, refusals[i].why);
      return 0;
    }
  }
  return 1;
}

static int backend_riscv_run(CompileContext *ctx) {
  if (!compile_refuse_riscv_flags(ctx->options)) {
    return 1;
  }
  if (ctx->machine_rules_pending) {
    fprintf(stderr,
            "Error: a rule over the Machine cannot be checked on %s: the "
            "RISC-V backend gives rules no frame, spill or loop record to "
            "read; take the rule out of this build\n",
            mtlc_target()->triple);
    return 1;
  }
  if (!ctx->options->riscv_rival) {
    compile_note_riscv_inert(ctx);
  }
  if (!ctx->options->optimize && mtlc_target_is_riscv_linux(mtlc_target())) {
    ir_note_parallel_loops_unverified(ctx->ir_program);
  }
  return compile_emit_riscv(ctx->ir_program, ctx->program, ctx->options);
}

static const MtlcBackend MTLC_BACKENDS[] = {
    {"PTX", MTLC_BACKEND_DEVICE, backend_ptx_selected, backend_ptx_run},
    {"SPIR-V", MTLC_BACKEND_DEVICE, backend_spirv_selected, backend_spirv_run},
    {"Metal", MTLC_BACKEND_DEVICE, backend_metal_selected, backend_metal_run},
    {"AArch64", MTLC_BACKEND_HOST, backend_arm64_selected, backend_arm64_run},
    {"RISC-V", MTLC_BACKEND_HOST, backend_riscv_selected, backend_riscv_run},
};

#define MTLC_BACKEND_COUNT                                                     \
  (sizeof(MTLC_BACKENDS) / sizeof(MTLC_BACKENDS[0]))

static const MtlcBackend *mtlc_backend_selected(const CompilerOptions *options,
                                                MtlcBackendFamily family) {
  for (size_t i = 0; i < MTLC_BACKEND_COUNT; i++) {
    if (MTLC_BACKENDS[i].family == family &&
        MTLC_BACKENDS[i].selected(options)) {
      return &MTLC_BACKENDS[i];
    }
  }
  return NULL;
}

static int compile_stage_device_targets(CompileContext *ctx) {
  const MtlcBackend *backend =
      mtlc_backend_selected(ctx->options, MTLC_BACKEND_DEVICE);
  if (backend) {
    return backend->run(ctx);
  }
  if (!ir_program_lower_gpu_launches(ctx->ir_program)) {
    fprintf(stderr,
            "Error: Failed to lower GPU launches for the host runtime\n");
    return 1;
  }
  backend = mtlc_backend_selected(ctx->options, MTLC_BACKEND_HOST);
  if (backend) {
    int result = backend->run(ctx);
    if (result == 0 && compile_targets_riscv() &&
        ctx->error_reporter->count > 0) {
      error_reporter_print_errors(ctx->error_reporter);
    }
    return result;
  }
  return COMPILE_CONTINUE;
}

static int compile_stage_hooks(CompileContext *ctx) {
  CompilerOptions *options = ctx->options;
  if (compiler_options_use_profile_runtime(options) &&
      !ir_profile_instrument_program(ctx->ir_program)) {
    fprintf(stderr, "Error: Failed to instrument IR for runtime profiling\n");
    return 1;
  }
  if (options->pgo_gen && options->pgo_use) {
    fprintf(stderr, "Error: --pgo-gen and --pgo-use are mutually exclusive\n");
    return 1;
  }
  if (options->pgo_gen && !ir_profile_instrument_blocks(ctx->ir_program)) {
    fprintf(stderr, "Error: Failed to instrument IR for profile generation\n");
    return 1;
  }
  if (options->pgo_use &&
      !ir_pgo_load_profile(options->pgo_use, ctx->ir_program)) {
    fprintf(stderr, "Error: Could not read a usable profile from '%s'\n",
            options->pgo_use);
    return 1;
  }
  if (!options->debug_hooks) {
    return COMPILE_CONTINUE;
  }
  if (compiler_options_use_profile_runtime(options)) {
    fprintf(stderr,
            "Error: --debug-hooks and --profile-runtime are mutually "
            "exclusive\n");
    return 1;
  }
  if (options->optimize) {
    fprintf(stderr,
            "Error: --debug-hooks requires an unoptimized build (drop "
            "--release/-O; optimized code moves and deletes the hooks)\n");
    return 1;
  }
  if (!ir_debug_hooks_instrument_program(ctx->ir_program)) {
    fprintf(stderr, "Error: Failed to instrument IR for debugging\n");
    return 1;
  }
  return COMPILE_CONTINUE;
}

static int compile_wants_dead_function_sweep(const CompilerOptions *options) {
  return options->building_executable && !options->tracy &&
         !compiler_options_use_profile_runtime(options) &&
         !options->debug_hooks;
}

static int compile_sweep_dead_functions(CompileContext *ctx) {
  const CompilerOptions *options = ctx->options;
  int keep_exports = options->link_argument_count > 0 ||
                     options->shared_output || options->export_dynamic;
  if (!compile_wants_dead_function_sweep(options)) {
    return 1;
  }
  if (ir_program_eliminate_dead_functions(ctx->ir_program, keep_exports)) {
    return 1;
  }
  fprintf(stderr, "Error: Failed to eliminate dead functions\n");
  return 0;
}

static int compile_stage_optimize(CompileContext *ctx) {
  size_t i = 0;
  if (!ctx->ir_program->dead_functions_eliminated &&
      !compile_sweep_dead_functions(ctx)) {
    return 1;
  }
  if (ctx->options->optimize) {
    int opt_ok = 0;
    compiler_set_phase(PROFILE_PHASE_IR_OPTIMIZATION);
    ctx->phase_start = compiler_profile_begin(&ctx->profile);
    opt_ok = compile_optimize_ir(ctx->ir_program, ctx->program, ctx->options);
    compiler_profile_add(&ctx->profile, PROFILE_PHASE_IR_OPTIMIZATION,
                         ctx->phase_start);
    if (!opt_ok) {
      return 1;
    }
    if (ctx->options->report_meta) {
      meta_stage_print_pass_report(&ctx->meta_report, stdout);
    }
  } else if (!ir_check_rewrite_rules(ctx->ir_program)) {
    return 1;
  } else {
    ir_note_simd_contracts_unverified(ctx->ir_program);
    ir_note_parallel_loops_unverified(ctx->ir_program);
  }

  if (ctx->twin_snapshots) {
    IRTwinStats twin_stats;
    int twins_ok = ir_twins_recheck(
        ctx->ir_program, ctx->twin_snapshots, ctx->error_reporter,
        ctx->options->report_twins ? stdout : NULL, "after the optimizer",
        &twin_stats);
    ir_twins_snapshots_free(ctx->twin_snapshots);
    ctx->twin_snapshots = NULL;
    if (!twins_ok) {
      error_reporter_print_errors(ctx->error_reporter);
      return 1;
    }
  }
  ir_program_drop_rewrite_rules(ctx->ir_program);

  if (!compile_sweep_dead_functions(ctx)) {
    return 1;
  }
  for (i = 0; i < ctx->ir_program->function_count; i++) {
    ir_function_drop_dead_nops(ctx->ir_program->functions[i]);
  }
  return COMPILE_CONTINUE;
}

static int compile_stage_counters(CompileContext *ctx) {
  if (ctx->options->profile_runtime_ops &&
      !ir_profile_instrument_operation_counters(ctx->ir_program)) {
    fprintf(stderr, "Error: Failed to instrument IR operation counters for "
                    "runtime profiling\n");
    return 1;
  }
  if (ctx->options->profile_blocks &&
      !ir_profile_instrument_blocks(ctx->ir_program)) {
    fprintf(stderr,
            "Error: Failed to instrument IR basic-block counters for the "
            "codegen profile view\n");
    return 1;
  }
  code_generator_set_ir_program(ctx->code_generator, ctx->ir_program);
  return COMPILE_CONTINUE;
}

static void compile_write_ir_dump(CompileContext *ctx, const char *path) {
  FILE *ir_file = fopen(path, "w");
  if (!ir_file) {
    fprintf(stderr, "Warning: Could not create IR file '%s': %s\n", path,
            strerror(errno));
    return;
  }
  if (!ir_program_dump(ctx->ir_program, ir_file)) {
    fprintf(stderr, "Warning: Failed to write IR dump to '%s'\n", path);
  }
  fclose(ir_file);
  if (ctx->options->debug_mode) {
    printf("Generated IR dump: %s\n", path);
  }
}

static int compile_stage_dump_ir(CompileContext *ctx) {
  char *ir_output = NULL;
  if (!ctx->options->debug_mode && !ctx->options->dump_ir) {
    return COMPILE_CONTINUE;
  }
  compiler_set_phase(PROFILE_PHASE_IR_DUMP);
  ctx->phase_start = compiler_profile_begin(&ctx->profile);
  ir_output = build_sidecar_filename(ctx->output_filename, ".ir");
  if (!ir_output) {
    fprintf(stderr, "Warning: Failed to allocate IR output filename for '%s'\n",
            ctx->output_filename);
  } else {
    compile_write_ir_dump(ctx, ir_output);
    free(ir_output);
  }
  compiler_profile_add(&ctx->profile, PROFILE_PHASE_IR_DUMP, ctx->phase_start);
  return COMPILE_CONTINUE;
}

static int compile_stage_codegen(CompileContext *ctx) {
  int codegen_ok = 0;
  compiler_set_phase(PROFILE_PHASE_CODEGEN);
  ctx->phase_start = compiler_profile_begin(&ctx->profile);
  codegen_ok = ctx->arm64_object_output
                   ? 1
                   : compile_generate_code(ctx->code_generator);
  compiler_profile_add(&ctx->profile, PROFILE_PHASE_CODEGEN, ctx->phase_start);
  if (!codegen_ok) {
    return 1;
  }
  if (ctx->options->annotate_asm ||
      (ctx->options->explain_json && mir_annotate_enabled())) {
    mir_annotate_flush();
  }
  if (ctx->options->explain && ctx->options->optimize &&
      !ctx->arm64_object_output) {
    ir_explain_backend_flush();
  }
  return COMPILE_CONTINUE;
}

static int compile_stage_machine_rules(CompileContext *ctx) {
  IRRuleImage machine_image;
  IRRuleStats machine_stats;
  char *machine_error = NULL;
  int machine_ok = 0;
  if (!ctx->machine_rules_pending) {
    return COMPILE_CONTINUE;
  }
  if (ctx->explain_forced_for_rules) {
    ctx->options->explain = 0;
  }
  if (!rule_reflect_build_machine(ctx->type_checker, ctx->ir_program,
                                  ctx->input_filename, mtlc_target()->triple,
                                  ctx->effect_results, &machine_image,
                                  &machine_error)) {
    fprintf(stderr, "Error: %s\n",
            machine_error ? machine_error : "could not reflect the machine");
    free(machine_error);
    return 1;
  }
  machine_ok = ir_rules_run_kind(
      ctx->ir_program, &machine_image, ctx->error_reporter,
      ctx->options->report_rules ? stdout : NULL,
      ctx->options->rule_budget_set ? ctx->options->rule_budget : 0, 0,
      IR_RULE_OVER_MACHINE, &machine_stats);
  ir_rule_image_free(&machine_image);
  ir_program_drop_rules(ctx->ir_program);
  ctx->machine_rules_pending = 0;
  if (!machine_ok) {
    error_reporter_print_errors(ctx->error_reporter);
    return 1;
  }
  return COMPILE_CONTINUE;
}

static const char *compile_flat_entry_symbol(const IRProgram *ir_program) {
  for (size_t i = 0; i < ir_program->function_count; i++) {
    if (ir_program->functions[i] && ir_program->functions[i]->name &&
        strcmp(ir_program->functions[i]->name, "_start") == 0) {
      return "_start";
    }
  }
  return "main";
}

static const char *compile_image_entry_symbol(const CompileContext *ctx) {
  if (ctx->options->image_container == METTLE_IMAGE_EFI) {
    const char *entry = NULL;
    for (size_t i = 0; i < ctx->ir_program->function_count; i++) {
      const IRFunction *function = ctx->ir_program->functions[i];
      if (function && function->name &&
          strcmp(function->name, "mettle_efi_start") == 0) {
        return "mettle_efi_start";
      }
      if (function && function->name &&
          strcmp(function->name, "efi_main") == 0) {
        entry = "efi_main";
      }
    }
    if (entry) {
      return entry;
    }
  }
  return compile_flat_entry_symbol(ctx->ir_program);
}

static int compile_write_container(CompileContext *ctx,
                                   BinaryEmitter *emitter) {
  char image_error[512] = {0};
  int arm64 = mtlc_target()->arch == MTLC_TARGET_ARCH_AARCH64;
  const char *entry = compile_image_entry_symbol(ctx);
  const char *path = ctx->options->flat_output;
  int ok;
  if (ctx->options->image_container == METTLE_IMAGE_EFI) {
    ok = binary_emitter_write_efi(emitter, path, arm64 ? 0xAA64u : 0x8664u,
                                  entry, image_error, sizeof(image_error));
    if (ok) {
      fprintf(stderr, "Wrote UEFI application '%s' entered at '%s'\n", path,
              entry);
    }
  } else {
    ok = binary_emitter_write_elf_image(
        emitter, path, arm64 ? 183u : 62u, mtlc_target()->image_base, entry,
        image_error, sizeof(image_error));
    if (ok) {
      fprintf(stderr, "Wrote ELF image '%s' at 0x%llx entered at '%s'\n",
              path, (unsigned long long)mtlc_target()->image_base, entry);
    }
  }
  if (!ok) {
    fprintf(stderr, "Error: Could not create %s '%s': %s\n",
            ctx->options->image_container == METTLE_IMAGE_EFI
                ? "UEFI application"
                : "ELF image",
            path, image_error[0] ? image_error : "Unknown error");
  }
  return ok;
}

static int compile_write_flat_image(CompileContext *ctx) {
  BinaryEmitter *binary_emitter =
      code_generator_get_binary_emitter(ctx->code_generator);
  char flat_error[512] = {0};
  if (ctx->options->image_container != METTLE_IMAGE_FLAT) {
    return compile_write_container(ctx, binary_emitter);
  }
  const unsigned char boot_signature[2] = {0x55, 0xAA};
  const unsigned char *trailer = NULL;
  size_t pad_to = 0;
  size_t trailer_size = 0;
  if (mtlc_target()->image_base == 0x7C00ull) {
    pad_to = 512;
    trailer = boot_signature;
    trailer_size = sizeof(boot_signature);
  }
  if (!binary_emitter_write_flat(binary_emitter, ctx->options->flat_output,
                                 mtlc_target()->image_base,
                                 compile_flat_entry_symbol(ctx->ir_program),
                                 pad_to, 0x00, trailer, trailer_size,
                                 flat_error, sizeof(flat_error))) {
    fprintf(stderr, "Error: Could not create flat image '%s': %s\n",
            ctx->options->flat_output,
            flat_error[0] ? flat_error : "Unknown error");
    return 0;
  }
  fprintf(stderr, "Wrote flat image '%s' at 0x%llx\n",
          ctx->options->flat_output,
          (unsigned long long)mtlc_target()->image_base);
  return 1;
}

static int compile_write_object(CompileContext *ctx) {
  BinaryEmitter *binary_emitter =
      code_generator_get_binary_emitter(ctx->code_generator);
  if (binary_emitter_write_object_file(binary_emitter, ctx->output_filename)) {
    return 1;
  }
  fprintf(stderr, "Error: Could not create object file '%s': %s\n",
          ctx->output_filename,
          binary_emitter_get_error(binary_emitter)
              ? binary_emitter_get_error(binary_emitter)
              : "Unknown error");
  return 0;
}

static int compile_write_arm64_object(CompileContext *ctx) {
  char arm64_error[512] = {0};
  ctx->ir_program->traced_traps =
      ctx->options && ctx->options->generate_stack_trace_support;
  if (ctx->options->flat_output &&
      ctx->options->image_container != METTLE_IMAGE_FLAT) {
    BinaryEmitter *emitter = arm64_ir_build_image(
        ctx->ir_program, compile_image_entry_symbol(ctx), arm64_error,
        sizeof(arm64_error));
    int ok;
    if (!emitter) {
      fprintf(stderr, "Error: Could not build the AArch64 image '%s': %s\n",
              ctx->options->flat_output,
              arm64_error[0] ? arm64_error : "Unknown error");
      return 0;
    }
    ok = compile_write_container(ctx, emitter);
    binary_emitter_destroy(emitter);
    return ok;
  }
  if (ctx->options->flat_output) {
    if (arm64_ir_write_flat(ctx->ir_program, ctx->options->flat_output,
                            mtlc_target()->image_base,
                            compile_flat_entry_symbol(ctx->ir_program),
                            arm64_error, sizeof(arm64_error))) {
      fprintf(stderr, "Wrote flat image '%s' at 0x%llx\n",
              ctx->options->flat_output,
              (unsigned long long)mtlc_target()->image_base);
      return 1;
    }
    fprintf(stderr, "Error: Could not create flat image '%s': %s\n",
            ctx->options->flat_output,
            arm64_error[0] ? arm64_error : "Unknown error");
    return 0;
  }
  if (arm64_ir_write_object(ctx->ir_program, ctx->output_filename, arm64_error,
                            sizeof(arm64_error))) {
    return 1;
  }
  fprintf(stderr, "Error: Could not create AArch64 object file '%s': %s\n",
          ctx->output_filename,
          arm64_error[0] ? arm64_error : "Unknown error");
  return 0;
}

static int compile_stage_write_output(CompileContext *ctx) {
  int written = 0;
  compiler_set_phase(PROFILE_PHASE_WRITE_OUTPUT);
  ctx->phase_start = compiler_profile_begin(&ctx->profile);
  if (ctx->arm64_object_output) {
    written = compile_write_arm64_object(ctx);
    if (ctx->options->explain && ctx->options->optimize) {
      ir_explain_backend_flush();
    }
  } else if (ctx->options->flat_output) {
    written = compile_write_flat_image(ctx);
  } else {
    written = compile_write_object(ctx);
  }
  compiler_profile_add(&ctx->profile, PROFILE_PHASE_WRITE_OUTPUT,
                       ctx->phase_start);
  return written ? COMPILE_CONTINUE : 1;
}

static const char *compile_debug_suffix(const char *format) {
  if (strcasecmp(format, "stabs") == 0) {
    return ".stabs";
  }
  if (strcasecmp(format, "map") == 0) {
    return ".map";
  }
  if (strcasecmp(format, "dwarf") != 0) {
    fprintf(stderr, "Warning: Unknown debug format '%s', defaulting to dwarf\n",
            format);
  }
  return ".dwarf";
}

static int compile_write_debug_sidecar(CompileContext *ctx) {
  const char *format = (ctx->options->debug_format &&
                        ctx->options->debug_format[0] != '\0')
                           ? ctx->options->debug_format
                           : "dwarf";
  const char *suffix = compile_debug_suffix(format);
  char *debug_output = build_sidecar_filename(ctx->output_filename, suffix);
  if (!debug_output) {
    fprintf(stderr,
            "Error: Failed to allocate debug output filename for '%s'\n",
            ctx->output_filename);
    return 0;
  }
  if (strcasecmp(format, "stabs") == 0) {
    debug_info_generate_stabs(ctx->debug_info, debug_output);
  } else if (strcasecmp(format, "map") == 0) {
    debug_info_generate_debug_map(ctx->debug_info, debug_output);
  } else {
    debug_info_generate_dwarf(ctx->debug_info, debug_output);
  }
  if (ctx->options->debug_mode) {
    printf("Generated debug info: %s\n", debug_output);
  }
  free(debug_output);
  return 1;
}

static int compile_stage_debug_info(CompileContext *ctx) {
  CompilerOptions *options = ctx->options;
  int written = 1;
  compiler_set_phase(PROFILE_PHASE_DEBUG_INFO);
  ctx->phase_start = compiler_profile_begin(&ctx->profile);
  if (ctx->debug_info) {
    if (options->debug_mode || options->generate_debug_symbols ||
        options->generate_line_mapping) {
      written = compile_write_debug_sidecar(ctx);
    }
    if (written && options->generate_stack_trace_support &&
        options->debug_mode) {
      printf("Embedded runtime stack trace support enabled\n");
    }
  }
  compiler_profile_add(&ctx->profile, PROFILE_PHASE_DEBUG_INFO,
                       ctx->phase_start);
  return written ? COMPILE_CONTINUE : 1;
}

static int compile_stage_check_done(CompileContext *ctx) {
  if (!ctx->options->check_mode) {
    return COMPILE_CONTINUE;
  }
  int warnings = error_reporter_get_warning_count(ctx->error_reporter);
  int unverified = 0;
  if (ctx->error_reporter->count > 0) {
    error_reporter_print_errors(ctx->error_reporter);
  }
  if (ctx->program && ctx->program->type == AST_PROGRAM &&
      ctx->program->data) {
    Program *prog = (Program *)ctx->program->data;
    for (size_t i = 0; i < prog->declaration_count; i++) {
      ASTNode *decl = prog->declarations[i];
      const FunctionDeclaration *fn =
          decl && decl->type == AST_FUNCTION_DECLARATION
              ? (const FunctionDeclaration *)decl->data
              : NULL;
      if (fn && (fn->is_noalloc || fn->is_inline_contract) &&
          decl->location.filename && ctx->input_filename &&
          strcmp(decl->location.filename, ctx->input_filename) == 0) {
        unverified++;
      }
    }
  }
  if (warnings > 0) {
    printf("%s: no errors, %d warning%s\n", ctx->input_filename, warnings,
           warnings == 1 ? "" : "s");
  } else {
    printf("%s: no errors\n", ctx->input_filename);
  }
  if (unverified > 0) {
    printf("%s: %d `@noalloc`/`@inline!` contract%s not checked; run "
           "`mettle --build -O` to check %s\n",
           ctx->input_filename, unverified, unverified == 1 ? "" : "s",
           unverified == 1 ? "it" : "them");
  }
  return 0;
}

static int compile_stage_report(CompileContext *ctx) {
  if (ctx->error_reporter->count > 0) {
    error_reporter_print_errors(ctx->error_reporter);
  }
  if (ctx->options->debug_mode) {
    printf("Successfully compiled '%s' to '%s'\n", ctx->input_filename,
           ctx->output_filename);
  }
  return COMPILE_CONTINUE;
}

static const CompileStage COMPILE_STAGES[] = {
    compile_stage_parse,
    compile_stage_imports,
    compile_stage_monomorphize,
    compile_stage_metaprograms,
    compile_stage_type_check,
    compile_stage_metaprogram_report,
    compile_stage_type_reports,
    compile_stage_proof_budget,
    compile_stage_ownership,
    compile_stage_expand,
    compile_stage_explain_expand,
    compile_stage_drop_tests,
    compile_stage_lowering_modes,
    compile_stage_lower_ir,
    compile_stage_embed_kernels,
    compile_stage_swap_check,
    compile_stage_effects,
    compile_stage_twins,
    compile_stage_purity,
    compile_stage_rules,
    compile_stage_instrument_program,
    compile_stage_machine,
    compile_stage_trace_rules,
    compile_stage_comptime,
    compile_stage_safety,
    compile_stage_deadlines,
    compile_stage_device_targets,
    compile_stage_hooks,
    compile_stage_check_done,
    compile_stage_optimize,
    compile_stage_expand_passes,
    compile_stage_counters,
    compile_stage_dump_ir,
    compile_stage_codegen,
    compile_stage_machine_rules,
    compile_stage_write_output,
    compile_stage_debug_info,
    compile_stage_report,
};

int compile_file(const char *input_filename, const char *output_filename,
                 CompilerOptions *options) {
  CompileContext ctx = {0};
  const char *open_error = NULL;
  int result = 0;
  size_t i = 0;

  ctx.input_filename = input_filename;
  ctx.output_filename = output_filename;
  ctx.options = options;
  ctx.arm64_object_output = compile_targets_arm64_object(options);
  compiler_profile_init(&ctx.profile, options && options->profile);

  mettle_compiler_ctx_reset();
  mettle_compiler_ctx_set_input_filename(input_filename);
  mettle_compiler_ctx_set_current_filename(input_filename);
  if (options) {
    mettle_compiler_ctx_set_options(options->debug_compiler, options->dump_ir);
  }

  mettle_trust_mode_announce();
  compiler_set_phase(PROFILE_PHASE_READ_INPUT);
  ctx.phase_start = compiler_profile_begin(&ctx.profile);
  result = compile_read_source(input_filename, &ctx.source) ? 0 : 1;
  compiler_profile_add(&ctx.profile, PROFILE_PHASE_READ_INPUT, ctx.phase_start);
  if (result) {
    compiler_profile_print_compile(&ctx.profile, input_filename, 1);
    return 1;
  }

  compiler_set_phase(PROFILE_PHASE_INIT);
  ctx.phase_start = compiler_profile_begin(&ctx.profile);
  ctx.error_reporter = error_reporter_create(input_filename, ctx.source);
  if (!ctx.error_reporter) {
    fprintf(stderr, "Error: Could not initialize error reporter\n");
    free(ctx.source);
    compiler_profile_print_compile(&ctx.profile, input_filename, 1);
    return 1;
  }
  compiler_set_phase(PROFILE_PHASE_LEXICAL_VALIDATION);
  ctx.phase_start = compiler_profile_begin(&ctx.profile);
  compiler_profile_add(&ctx.profile, PROFILE_PHASE_LEXICAL_VALIDATION,
                       ctx.phase_start);

  compiler_set_phase(PROFILE_PHASE_INIT);
  ctx.phase_start = compiler_profile_begin(&ctx.profile);
  open_error = compile_session_open(&ctx);
  if (open_error) {
    error_reporter_add_error(ctx.error_reporter, ERROR_INTERNAL,
                             source_location_create(0, 0), open_error);
    error_reporter_print_errors(ctx.error_reporter);
    result = 1;
  } else {
    compile_session_configure(&ctx);
  }
  compiler_profile_add(&ctx.profile, PROFILE_PHASE_INIT, ctx.phase_start);

  for (i = 0; !result && i < sizeof(COMPILE_STAGES) / sizeof(COMPILE_STAGES[0]);
       i++) {
    int stage = COMPILE_STAGES[i](&ctx);
    if (stage != COMPILE_CONTINUE) {
      result = stage;
      break;
    }
  }

  compile_session_close(&ctx);
  compiler_profile_print_compile(&ctx.profile, input_filename, result);
  return result;
}

void print_usage(const char *program_name) {
  printf("Usage: %s [options] <input.mettle>\n", program_name);
  printf("       %s check <file>           Report every error and warning; "
         "write no file\n",
         program_name);
  printf("       %s help [topic]\n", program_name);
  printf("       %s docs [topic]\n", program_name);
  printf("       %s pkg <command>    Add and install packages; 'pkg help' for the commands\n",
         program_name);
  printf("       %s explain <CODE>   Explain a code: a diagnostic (E0004, M0103) or an --explain\n"
         "                            decision (dot-shape-address); 'list' for the index\n",
         program_name);
  printf("       %s target <triple>            Print a built-in target's description as\n"
         "                           Mettle; `--target desc.mettle` builds for one\n",
         program_name);
  printf("       %s run [flags] <file> [args...]\n"
         "                           Build <file> with [flags] in a temporary\n"
         "                           directory, run it with [args...], and exit\n"
         "                           with the program's exit code\n",
         program_name);
  printf("       %s test <file> [--filter=S]   Run @test functions in the compile-time\n"
         "                           interpreter (instant; no codegen or linking)\n",
         program_name);
  printf("       %s trace <file> <fn> [args...] Interpret a function and print a\n"
         "                           line-by-line value trace\n",
         program_name);
  printf("       %s prove <file> [--goals] [--interactive T]\n"
         "                           Check every theorem and report each one\n",
         program_name);
  printf("       %s smt <file.smt2> [--stats]  Decide an SMT-LIB 2 problem with\n"
         "                           checked refutations and models\n",
         program_name);
  printf("       %s prove-compiler           Prove the optimizer's peephole\n"
         "                           identities against the IR semantics\n",
         program_name);
  printf("       %s expand <file> [--focus]   Print the program with every\n"
         "                           drop and move the compiler inserts written out\n",
         program_name);
  printf("       %s why <file> <fn> <effect>  Print the chain that established\n"
         "                           a fact the build rested on\n",
         program_name);
  printf("       %s translate <file.c> -o <file.mettle>   Translate C to Mettle\n",
         program_name);
  printf("       %s tune <file> --space S ...  Search a tuning space by building\n"
         "                           and timing each point\n",
         program_name);
  printf("       %s machine <file>           Print the machine a description\n"
         "                           declares\n",
         program_name);
  printf("       %s emulate <file>           Assemble the program for its machine,\n"
         "                           decode it back and run it\n",
         program_name);
  printf("       %s isa check <isa>          Check an instruction set declared in\n"
         "                           Mettle and print what each instruction\n"
         "                           reads and writes\n",
         program_name);
  printf("       %s isa asm <isa> <file.asm> -o <image>   Assemble for it\n",
         program_name);
  printf("       %s isa disasm <isa> <image>  Disassemble an image\n",
         program_name);
  printf("       %s isa corpus <isa> -o <dir>  Write every instruction with many\n"
         "                           operands, round-tripped through text\n",
         program_name);
  printf("       %s isa emulator <isa> [-o <exe>]  Print or build its emulator\n",
         program_name);
  printf("       %s emulate <isa> <image>    Run an image on the compiled emulator\n",
         program_name);
  printf("       %s swap-check <file> --old F --new G   Check that G can\n"
         "                           replace F: same signature, same behavior\n",
         program_name);
  printf("       %s check-trace <file> <trace>   Check a recorded run against\n"
         "                           the program's trace rules\n",
         program_name);
  printf("       %s live <file>              Run the program and apply each\n"
         "                           saved change to it while it runs\n",
         program_name);
  printf("       %s gpu                      Report the GPU and driver this\n"
         "                           machine has\n",
         program_name);
  printf("Options:\n");
  printf("  --error-format=F    Diagnostic output format: human (default), short\n"
         "                      (one line per diagnostic and one for its help) or json\n"
         "                      (one JSON object per diagnostic on stderr, for tooling)\n");
  printf("  --pgo               Run main() in the compiler's interpreter, sandboxed and\n"
         "                      deterministic, and give the call counts it measured to\n"
         "                      the optimizer. A hot callee skips the inliner's size\n"
         "                      budget as if marked @inline. Needs no instrumented build\n"
         "                      and no training run. Implies -O. METTLE_PGO_HOT sets the\n"
         "                      threshold.\n");
  printf("  --pgo-gen           Instrument basic blocks for a measured profile.\n"
         "                      Run the program, then feed the sidecar back with\n"
         "                      --pgo-use. METTLE_PROFILE_OUT names the sidecar.\n");
  printf("  --pgo-use=FILE      Optimize with counts measured by a --pgo-gen run.\n");
  printf("  --assume-no-signed-overflow\n"
         "                      Signed int8/int16/int32 arithmetic never leaves\n"
         "                      its type, so results skip the wrap truncation.\n"
         "                      Unsigned still wraps. See docs/types.md.\n");
  printf("  --verify            Translation validation: after every optimization pass,\n"
         "                      execute each changed function's before/after IR on\n"
         "                      generated inputs and compare behavior. A diverging pass\n"
         "                      is reported with a concrete counterexample, quarantined\n"
         "                      for that function, and the build continues from the\n"
         "                      validated IR. Implies -O.\n");
  printf("  --no-bounds-checks  Drop the array, slice and string index checks a\n"
         "                      release build keeps where the solver cannot prove\n"
         "                      the index in bounds\n");
  printf("  --verify-stages     Prove each function's optimized IR equal to its IR\n"
         "                      before each optimizer stage, by SMT with a checked\n"
         "                      refutation, falling back to execution on generated\n"
         "                      inputs when the proof is out of reach. Proofs are\n"
         "                      cached between builds. Implies -O.\n");
  printf("  --allow-faults      Build a program the compiler proves will fault,\n"
         "                      such as a use after free, reporting each proof\n"
         "                      as a warning. For testing a crash handler or a\n"
         "                      --safe check.\n");
  printf("  -i <file>           Input file\n");
  printf("  -o <file>           Output file (default: output.obj/output.o, or "
         "executable path with --build)\n");
  printf("  -I <dir>            Add import search directory (repeatable)\n");
  printf("  --stdlib <dir>      Set stdlib root directory (default: auto-detect "
         "bundled stdlib, then ./stdlib)\n");
  printf("  --build             Compile and link to an executable (COFF/PE on "
         "Windows, ELF on Linux)\n");
  printf("  --quiet             With --build, do not print the \"Built executable\"\n"
         "                      line\n");
  printf("  --emit-obj          Emit a native object directly (default)\n");
  printf("  --target <triple>   Compile for another machine: x86_64-windows,\n"
         "                      x86_64-linux, x86_64-none, aarch64-linux,\n"
         "                      aarch64-none, i386-none, i686-none,\n"
         "                      i8086-none, riscv64-none, riscv32-none,\n"
         "                      riscv64-linux, riscv32-linux. The\n"
         "                      16- and 32-bit targets and the RISC-V targets\n"
         "                      emit a flat image only (--emit-flat)\n");
  printf("  --image-base <addr> Load address of the linked image, replacing "
         "the\n"
         "                      format's default (e.g. 0x7c00 for a boot "
         "sector)\n");
  printf("  --emit-flat <file>  Write a raw image with no object or executable\n"
         "                      container, laid out at --image-base. At 0x7c00\n"
         "                      it is padded to 512 bytes and signed 0x55AA\n");
  printf("  --emit-elf <file>   x86_64-none and aarch64-none: write the linked\n"
         "                      kernel as an ELF executable at --image-base,\n"
         "                      with its symbols. RISC-V boards, beside\n"
         "                      --emit-flat: the same image as ELF, and with\n"
         "                      -g its line and frame information\n");
  printf("  --emit-efi <file>   x86_64-uefi and aarch64-uefi: write a UEFI\n"
         "                      application entered at efi_main, which the\n"
         "                      firmware loads and relocates\n");
  printf(
      "  --emit-profile-map <file>\n"
      "                      RISC-V: write where each branch and call of the\n"
      "                      image is, keyed by function and branch number,\n"
      "                      for a block-count profile of that image\n");
  printf(
      "  --profile-use <file> --profile-map <file>\n"
      "                      RISC-V: take branch and call frequencies from a\n"
      "                      block-count profile of the build that wrote the\n"
      "                      map, in place of the static estimate\n");
  printf("  --emit-arm64        Emit a self-contained AArch64 Linux "
         "executable\n");
  printf("  --emit-arm64-obj    Emit an AArch64 relocatable object (link it "
         "on an\n"
         "                      ARM machine); the default output on an ARM "
         "host\n");
  printf("  --emit-ptx          Emit declared kernels as NVIDIA PTX (targets the\n"
         "                      local GPU, and the PTX ISA its driver can load,\n"
         "                      when one is visible; otherwise DGX Spark GB10,\n"
         "                      PTX 8.8 / sm_121a)\n");
  printf("  --gpu-info          Report the local GPUs, the driver, ptxas, and\n"
         "                      the target --emit-ptx would pick; no input file\n");
  printf("  --emit-kernel-decls[=F]\n"
         "                      With --emit-ptx, also write each kernel's\n"
         "                      host-side `extern kernel` declaration, so an\n"
         "                      importing host cannot drift from the module\n"
         "                      it launches (default: <output>.mettle)\n");
  printf("  --gpu-arch=A        PTX profile: native (this machine, and fail if\n"
         "                      there is none), gb10, portable (compute_75),\n"
         "                      sm_NN, or compute_NN\n");
  printf("  --ptx-version=M.m   Override the emitted PTX ISA version\n");
  printf("  --gpu-tier          Build one tier: leave out each kernel the target\n"
         "                      cannot run (its `needs`, or a construct the\n"
         "                      target lacks) and assemble the rest with ptxas\n");
  printf("  --gpu-tiers=A,B,..  Build every named tier, highest first. With\n"
         "                      --emit-ptx: one module a tier (out.ptx, then\n"
         "                      out.<tier>.ptx). With --build: all of them in\n"
         "                      the executable, which loads the first its GPU\n"
         "                      runs\n");
  printf("  --no-gpu-line-tables\n"
         "                      Leave the .file and .loc line table out of the\n"
         "                      emitted PTX\n");
  printf("  --report-occupancy  With --emit-ptx: run ptxas -v on the emitted\n"
         "                      module and print each kernel's registers per\n"
         "                      thread plus the occupancy ceiling they imply,\n"
         "                      with whole-card fill thresholds when the SM\n"
         "                      count is known\n");
  printf("  --sms=N             SM count for those fill thresholds (default:\n"
         "                      ask the local driver; omitted when neither\n"
         "                      answers)\n");
  printf("  --gpu-checks        Emit the trap for each kernel-side\n"
         "                      gpu_assert; without it they cost nothing\n");
  printf("  --report-launches   List every dispatch site with the grid and\n"
         "                      block the compiler can fold, and the kernel\n"
         "                      each names\n");
  printf("  --report-gpu-types  Say what the device address-space, alignment,\n"
         "                      layout and uniformity analyses concluded, and\n"
         "                      what they cost\n");
  printf("  --gpu-tensor-tuple-budget=N\n"
         "                      PTX resident-fragment ceiling (0=architecture\n"
         "                      default); enables measured resident/replay variants\n"
         "                      without changing source or shared IR\n");
  printf("  --emit-spirv        Emit declared kernels as OpenCL SPIR-V\n");
  printf("  --emit-metal        Emit declared kernels as Metal Shading Language\n");
  printf("  --metal-version=V   Metal language version: 3.1, 3.2 (default), 4.0, 4.1\n");
  printf("  --gpu-provider=P    std/gpu runs launches through cuda or metal (metal on macOS)\n");
  printf("  --metal-fast-math   Let Metal reassociate and contract float math\n");
  printf("  --linker <mode>     Linker backend: auto, internal, gcc, or msvc "
         "(default: internal with --build, otherwise %s)\n",
         linker_mode_name(LINKER_MODE_AUTO));
  printf("  --subsystem <kind>  Windows subsystem: console or windows. A windows "
         "image gets no console window\n");
  printf("  --link-arg <arg>    Pass an extra linker argument (repeatable; "
         "use with --build)\n");
  printf("  -l<name>            Bind shared library lib<name>.so (ELF; "
         "repeatable, attached form only)\n");
  printf("  -L<dir>             Search <dir> for shared libraries "
         "(ELF; repeatable)\n");
  printf("  --rpath <dir>       Record <dir> in DT_RUNPATH (ELF; "
         "repeatable)\n");
  printf("  --shared            Emit a shared object instead of a program "
         "(ELF .so, Windows .dll)\n");
  printf("  --soname <name>     DT_SONAME for --shared output (ELF); DLL export "
         "name on Windows\n");
  printf("  --export-dynamic    Publish the program's own symbols so a loaded "
         "library can bind them\n");
  printf("  --pie               Position-independent executable "
         "(riscv64-linux, riscv32-linux)\n");
  printf("  --dynamic-linker <path>\n");
  printf("                      Program loader for PT_INTERP (default "
         "%s)\n",
         METTLE_DEFAULT_ELF_INTERPRETER);
  printf("  --tracy             Link std/tracy with the Tracy profiler "
         "(requires --build)\n");
  printf("  --tracy-dir <dir>   Tracy repo root (default: TRACY_DIR env, then "
         ".mettle\\tracy_dir)\n");
  printf("  -d, --debug         Enable debug output and symbols\n");
  printf("  --dump-ast          Write parsed AST sidecar (.ast)\n");
  printf("  --dump-ir           Write optimized IR sidecar (.ir) without debug metadata\n");
  printf("  --simd-report       Report what each @simd loop became (needs -O/--release)\n");
  printf("  --report-rules      Print the verdict and interpreter steps of every @rule\n");
  printf("  --check-proofs      Trap at run time when a value the compiler proved to be a\n"
         "                      declared type is not one (survives --release)\n");
  printf("  --check-tasks       Trap at run time when a pointer handed to a task lies in\n"
         "                      the stack of the thread that spawned it\n");
  printf("  --check-overflow    Trap at run time when a signed +, - or * leaves its type;\n"
         "                      a declared range that bounds the operands deletes the\n"
         "                      check\n");
  printf("  --record-trace      Write what the run did to METTLE_TRACE (default\n"
         "                      mettle-trace.txt), for `mettle check-trace` to hold the\n"
         "                      trace rules to\n");
  printf("  check-trace <file.mettle> <trace>   Run the file's @rule over Trace against a\n"
         "                      run that --record-trace wrote down\n");
  printf("  --report-deadlines  Print each `where cycles < N` deadline, what its longest\n"
         "                      path costs, and whether it was proven or measured\n");
  printf("  --measure-cycles    Time every block a deadline can reach with the CPU's cycle\n"
         "                      counter and print the most each took when main returns\n"
         "                      or cycles_report() runs\n");
  printf("  --block-cycles=F    Price those blocks from what a --measure-cycles program\n"
         "                      printed, saved in F, in place of the cost model\n");
  printf("  --check-deadlines   Count what a path costs while the program runs and\n"
         "                      trap when it passes the longest path the compiler proved\n");
  printf("  --check-effects     Trap at run time when an effect the compiler proved absent\n"
         "                      is performed, or one it proved provided is not (survives\n"
         "                      --release)\n");
  printf("  --report-target     Print the target in effect as a Mettle TargetDesc\n");
  printf("  --rule-budget=N     Fail the build when the rules spend more than N steps\n");
  printf("  --report-meta       Print what metafunctions ran and what they cost\n");
  printf("  --meta-budget=N     Fail the build when metafunctions spend more than N steps\n");
  printf("  --report-proofs     Print every declared-type proof, its route and its cost\n");
  printf("  --report-twins      Print what each `reference` twin was checked on\n");
  printf("  --fix               Apply the replacement lines failing @rules proposed\n");
  printf("  why <file> <fn> <effect>    Print the chain that made an effect hold\n");
  printf("  why <file> <line> <type>    Print the proof that made a conversion hold\n");
  printf("  --proof-budget=N    Fail the build when the prover spends more than N steps\n");
  printf("  --report-effects    Print what each function performs and needs, and the cost\n");
  printf("  --effect-budget=N   Fail the build when the effect pass spends more than N\n"
         "                      steps\n");
  printf("  --explain           Report every optimization decision in the input file --\n"
         "                      loop vectorization and call inlining, with the reason\n"
         "                      whenever the optimizer declined (needs -O/--release).\n"
         "                      Re-runs lead with what CHANGED since the last build,\n"
         "                      regressions first\n");
  printf("  --explain=SELECTOR  Narrow the report to one slice of it: missed,\n"
         "                      fixable, proven, loops, calls, a function name, or a\n"
         "                      decision code (the id in brackets after a verdict)\n");
  printf("  --explain-json      Also write <output-stem>.explain.json (machine-\n"
         "                      readable report; implies --explain)\n");
  printf("  --annotate-asm      Print the emitted assembly annotated with the codegen\n"
         "                      decision behind each instruction (spill, vectorized\n"
         "                      kernel, strength-reduced divide, ...), a per-op\n"
         "                      latency/throughput cost model, recovered loops with\n"
         "                      their port bottleneck, a register-lifetime map, and an\n"
         "                      instruction-mix summary; also writes a\n"
         "                      <output-stem>.annot.json sidecar. Implies -O and joins\n"
         "                      the --explain remarks. Pair with --asm-syntax=\n");
  printf("  --asm-syntax=S       Assembly syntax for --annotate-asm: intel, att, or\n"
         "                      both (default both)\n");
  printf("  --annotate-lines=A-B Focused codegen report for source lines A..B (or a\n"
         "                      single line A): the emitted asm, per-op cost, the loops\n"
         "                      covering the range, the registers live across it, and\n"
         "                      the optimizer's decisions. Compact, for tools/LLMs.\n");
  printf("  --annotate-fn=NAME   Restrict --annotate-lines/--annotate-asm to one\n"
         "                      function\n");
  printf("  --annotate-hot[=N]  Print the program's top N codegen hotspots (hottest\n"
         "                      loops by cycles/iteration and functions by weighted\n"
         "                      cost); default N=8. For tools/LLMs.\n");
  printf("  --ml-opt            Run the learned ML IR optimizer after the classical\n"
         "                      passes (experimental). A GNN flags redundancy/algebra\n"
         "                      classical missed; sound transforms realize each, and\n"
         "                      every applied rewrite is re-executed through the\n"
         "                      translation-validation interpreter and discarded on\n"
         "                      divergence. Enables -O. See docs/ml-opt.md; with\n"
         "                      --explain it reports each rewrite and its verdict.\n");
  printf("  --ml-opt-speculative  Also apply the model's unproven proposals (dead-\n"
         "                      code deletes). These stand ONLY when the validator\n"
         "                      can execute the function and finds no divergence.\n"
         "                      Implies --ml-opt.\n");
  printf("  -g, --debug-symbols Generate debug symbols\n");
  printf("  -l, --line-mapping  Generate source line mapping\n");
  printf("  -s, --stack-trace   Report a crash at the exact statement. Records\n"
         "                      a location per instruction, which the\n"
         "                      register-allocating backend carries through\n"
         "                      lowering\n");
  printf("  --no-crash-report   Drop the default crash report from a linked\n"
         "                      executable. By default a fault names itself,\n"
         "                      its address and the function it happened in,\n"
         "                      for about 8 KB and no change to codegen\n");
  printf("  --crash-report=<level> On a board: full (the default), addresses\n"
         "                      (one line of hex words; `mettle\n"
         "                      --decode-crash IMAGE` reads it back) or trap\n"
         "                      (a failed check is ebreak, nothing printed)\n");
  printf("  --debug-format <fmt> Debug format: dwarf, stabs, or map (default: "
         "dwarf)\n");
  printf("  -O, --optimize      Enable optimizations (-O1/-O2/-O3/-Os the same; "
         "-O0 off)\n");
  printf("  -r, --release       Optimize for size (enables -O, strips comments, "
         "and drops unreachable functions)\n");
  printf("  --prelude           Auto-import the standard prelude (std/io, "
         "std/net, etc.)\n");
  printf("  --profile           Print per-phase compilation timings\n");
  printf("  --profile-runtime   Emit function-level runtime timing report "
         "(disables inlining)\n");
  printf("  --profile-runtime-ops  Emit runtime op-class counters per function "
         "(after optimization)\n");
  printf("  --profile-blocks    Emit per-basic-block execution counters to a "
         ".mprof sidecar\n"
         "                      (path via METTLE_PROFILE_OUT); fuses with "
         "--annotate-asm for\n"
         "                      the VTune-style codegen profile view. Implies "
         "--profile-runtime\n");
  printf("  --debug-hooks       Instrument for the interactive source-level "
         "debugger (requires -O0; used by the editor's F5)\n");
  printf("  --safe              Check every memory access the compiler cannot "
         "prove in bounds (kept under --release)\n");
  printf("  --native-heap       Route new/malloc/calloc/realloc/free through "
         "the Mettle allocator (std/alloc)\n");
  printf("  --leaks             At exit, print every block still allocated "
         "with the line that took it\n");
  printf("  --board <name>      With riscv64-none or riscv32-none, compile "
         "the board's console and\n"
         "                      exit into the image (std/board/<name>; "
         "qemu-virt for QEMU's virt)\n");
  printf("  --isa <string>      With riscv64-none or riscv32-none, the "
         "instruction set to emit,\n"
         "                      e.g. rv32imac_zba_zbb (default: the board's, "
         "else rv64imc / rv32imc)\n");
  printf("  --abi <name>        With a RISC-V target, the calling convention: "
         "ilp32 or lp64\n"
         "                      (default), ilp32f, ilp32d, lp64f or lp64d "
         "(floats in f registers)\n");
  printf("  --objective <name>  With a RISC-V target, what --release optimizes "
         "for: balanced\n"
         "                      (default), size or speed\n");
  printf("  --stack-check       With --board, refuse an image whose stack has "
         "no proven bound\n");
  printf("  --stack-map <file>  With a RISC-V image, write the proven stack "
         "depth of each context\n");
  printf("  --core <name>       With a RISC-V target, whose timing --release "
         "estimates: generic\n"
         "                      (default, or the board's `core`) or "
         "hazard3 (the RP2350's)\n");
  printf("  --static            Accepted for compatibility; owned ELF builds are "
         "always static\n");
  printf("  --musl              Rejected; owned runtime builds never link musl\n");
  printf("  --debug-compiler    Track compiler context for internal error reports\n");
  printf("  -V, --version       Show version information\n");
  printf("  -h, --help          Show this help message\n");
  printf("\nExamples:\n");
  printf("  %s app.mettle -o app.obj\n", program_name);
  printf("      Compile to a native object file.\n");
  printf("  %s --build app.mettle -o app.exe\n", program_name);
  printf("      Self-contained build: COFF object + internal PE linker.\n");
  printf("  %s --build --release app.mettle -o app.exe\n", program_name);
  printf("      Optimized, comment-stripped release build.\n");
  printf("  %s --build --tracy app.mettle -o app.exe\n", program_name);
  printf("      Build with Tracy instrumentation (set TRACY_DIR or "
         "--tracy-dir).\n");
  printf("\nHelp:\n");
  printf("  %s help <topic>     Detail on a topic (" METTLE_HELP_TOPICS ")\n",
         program_name);
  printf("  %s help all         Print every topic\n", program_name);
  printf("  %s docs [topic]     Show the matching documentation file path\n",
         program_name);
}

char *read_file(const char *filename) {
  FILE *file = fopen(filename, "r");
  if (!file) {
    return NULL;
  }

  if (fseek(file, 0, SEEK_END) != 0) {
    fclose(file);
    return NULL;
  }
  long size = ftell(file);
  if (size < 0) {
    fclose(file);
    return NULL;
  }
  if (fseek(file, 0, SEEK_SET) != 0) {
    fclose(file);
    return NULL;
  }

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
  return buffer;
}
