#include "docs_embed.h"
#include <string.h>

#if defined(__APPLE__)
#define DOCS_SECTION ".const"
#define DOCS_LABEL(name) "_" #name
#else
#define DOCS_SECTION ".section .rodata"
#define DOCS_LABEL(name) #name
#endif

#define DOCS_EMBED(name, file)                                                 \
  __asm__(DOCS_SECTION "\n"                                                    \
          ".globl " DOCS_LABEL(mettle_doc_##name) "\n" DOCS_LABEL(             \
              mettle_doc_##name) ":\n"                                         \
          ".incbin \"docs/" file "\"\n"                                        \
          ".globl " DOCS_LABEL(mettle_doc_##name##_end) "\n" DOCS_LABEL(       \
              mettle_doc_##name##_end) ":\n"                                   \
          ".byte 0\n"                                                          \
          ".text\n");                                                          \
  extern const char mettle_doc_##name[];                                       \
  extern const char mettle_doc_##name##_end[];

#define DOCS_LIST(X)                                                           \
  X(syntax, "syntax.md", "syntax")                                             \
  X(quick_reference, "quick-reference.md", "quick-reference")                  \
  X(language, "LANGUAGE.md", "language")                                       \
  X(getting_started, "getting-started.md", "getting-started")                  \
  X(standard_library, "standard-library.md", "standard-library")               \
  X(types, "types.md", "types")                                                \
  X(expressions, "expressions.md", "expressions")                              \
  X(declarations, "declarations.md", "declarations")                           \
  X(control_flow, "control-flow.md", "control-flow")                           \
  X(lexical_structure, "lexical-structure.md", "lexical-structure")            \
  X(modules, "modules.md", "modules")                                          \
  X(imports, "imports.md", "imports")                                          \
  X(ownership, "ownership.md", "ownership")                                    \
  X(heap_allocation, "heap-allocation.md", "heap-allocation")                  \
  X(memory_safety, "memory-safety.md", "memory-safety")                        \
  X(borrow_checker, "borrow-checker.md", "borrow-checker")                     \
  X(diagnostics, "diagnostics.md", "diagnostics")                              \
  X(compilation, "compilation.md", "compilation")                              \
  X(testing, "testing.md", "testing")                                          \
  X(c_interop, "c-interop.md", "c-interop")                                    \
  X(effects, "effects.md", "effects")                                          \
  X(metaprogramming, "metaprogramming.md", "metaprogramming")                  \
  X(proofs, "proofs.md", "proofs")                                             \
  X(rules, "rules.md", "rules")                                                \
  X(rewrite_rules, "rewrite-rules.md", "rewrite-rules")                        \
  X(packages, "packages.md", "packages")                                       \
  X(runtime_model, "runtime-model.md", "runtime-model")                        \
  X(gpu, "gpu.md", "gpu")                                                      \
  X(gpu_architecture, "gpu-architecture.md", "gpu-architecture")               \
  X(bare_metal, "bare-metal.md", "bare-metal")                                 \
  X(isa, "isa.md", "isa")                                                      \
  X(uefi, "uefi.md", "uefi")                                                   \
  X(riscv, "riscv.md", "riscv")                                                \
  X(macos, "macos.md", "macos")                                                \
  X(shared_libraries, "shared-libraries.md", "shared-libraries")               \
  X(linker_build_pipelines, "linker-build-pipelines.md",                       \
    "linker-build-pipelines")                                                  \
  X(embedding, "embedding.md", "embedding")                                    \
  X(explain, "explain.md", "explain")                                          \
  X(explain_json, "explain-json.md", "explain-json")                           \
  X(live, "live.md", "live")                                                   \
  X(pgo, "pgo.md", "pgo")                                                      \
  X(ml_opt, "ml-opt.md", "ml-opt")                                             \
  X(ml_opt_oracle, "ml-opt-oracle.md", "ml-opt-oracle")                        \
  X(translate, "translate.md", "translate")                                    \
  X(translation_validation, "translation-validation.md",                       \
    "translation-validation")                                                  \
  X(known_limitations, "known-limitations.md", "known-limitations")            \
  X(environment, "environment.md", "environment")                              \
  X(architecture, "ARCHITECTURE.md", "architecture")                           \
  X(mettle_and_libmtlc, "mettle-and-libmtlc.md", "mettle-and-libmtlc")         \
  X(ideology, "ideology.md", "ideology")                                       \
  X(readme, "README.md", "readme")

#define DOCS_DECLARE(name, file, topic) DOCS_EMBED(name, file)
DOCS_LIST(DOCS_DECLARE)

typedef struct {
  const char *topic;
  const char *start;
  const char *end;
} MettleDoc;

#define DOCS_ENTRY(name, file, topic)                                          \
  {topic, mettle_doc_##name, mettle_doc_##name##_end},

static const MettleDoc g_docs[] = {DOCS_LIST(DOCS_ENTRY)};

size_t mettle_doc_count(void) { return sizeof(g_docs) / sizeof(g_docs[0]); }

const char *mettle_doc_topic(size_t index) {
  return index < mettle_doc_count() ? g_docs[index].topic : NULL;
}

const char *mettle_doc_text(size_t index, size_t *length) {
  if (index >= mettle_doc_count()) {
    return NULL;
  }
  if (length) {
    *length = (size_t)(g_docs[index].end - g_docs[index].start);
  }
  return g_docs[index].start;
}

int mettle_doc_find(const char *topic) {
  static const struct {
    const char *alias;
    const char *topic;
  } aliases[] = {
      {"stdlib", "standard-library"}, {"std", "standard-library"},
      {"build", "compilation"},       {"compile", "compilation"},
      {"runtime", "runtime-model"},   {"heap", "heap-allocation"},
      {"gc", "runtime-model"},        {"interop", "c-interop"},
      {"c", "c-interop"},             {"errors", "diagnostics"},
      {"warnings", "diagnostics"},    {"verify", "translation-validation"},
      {"test", "testing"},            {"trace", "testing"},
      {"pkg", "packages"},            {"baremetal", "bare-metal"},
      {"risc-v", "riscv"},            {"cheatsheet", "syntax"},
      {"quick", "quick-reference"},   {"ref", "quick-reference"},
      {"strings", "types"},           {"memory", "memory-safety"},
      {"leaks", "heap-allocation"},   {"sort", "standard-library"},
      {"format", "expressions"},      {"methods", "declarations"},
  };
  if (!topic) {
    return -1;
  }
  for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
    if (strcmp(topic, aliases[i].alias) == 0) {
      topic = aliases[i].topic;
      break;
    }
  }
  size_t length = strlen(topic);
  if (length > 3 && strcmp(topic + length - 3, ".md") == 0) {
    length -= 3;
  }
  for (size_t i = 0; i < mettle_doc_count(); i++) {
    if (strlen(g_docs[i].topic) == length &&
        strncmp(g_docs[i].topic, topic, length) == 0) {
      return (int)i;
    }
  }
  return -1;
}
