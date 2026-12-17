#include "codegen/binary/internal.h"
#include "common.h"
#include "codegen/target.h"
#include "codegen/binary/mir.h"
#include "codegen/binary/mir_annotate.h"
#include "codegen/binary/mir_external.h"
#include "ir/ir_machine.h"
#include "compiler/compiler_crash.h"
#include "compiler/function_jobs.h"
#include "ir/ir_optimize.h"
#include "ir/ir_pgo.h"
#include <limits.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <time.h>

#define CG_TIME_MAX 48
static struct {
  const char *name;
  double ticks;
  unsigned long long runs;
} g_cg_times[CG_TIME_MAX];
static size_t g_cg_time_count;

int cg_time_enabled(void) {
  static MTLC_THREAD_LOCAL int cached = -1;
  if (cached < 0) {
    cached = mettle_env_flag("METTLE_TIME_CODEGEN");
  }
  return cached;
}

double cg_time_begin(void) {
  return cg_time_enabled() ? mettle_now_ms() : 0.0;
}

void cg_time_end(const char *name, double started) {
  double spent;
  if (!cg_time_enabled() || !name) {
    return;
  }
  spent = mettle_now_ms() - started;
  for (size_t i = 0; i < g_cg_time_count; i++) {
    if (g_cg_times[i].name == name ||
        strcmp(g_cg_times[i].name, name) == 0) {
      g_cg_times[i].ticks += spent;
      g_cg_times[i].runs++;
      return;
    }
  }
  if (g_cg_time_count < CG_TIME_MAX) {
    g_cg_times[g_cg_time_count].name = name;
    g_cg_times[g_cg_time_count].ticks = spent;
    g_cg_times[g_cg_time_count].runs = 1;
    g_cg_time_count++;
  }
}

void cg_time_report(void) {
  if (!cg_time_enabled()) {
    return;
  }
  fprintf(stderr, "-- codegen stage times (cumulative milliseconds) --\n");
  for (size_t dumped = 0; dumped < g_cg_time_count; dumped++) {
    double best = -1.0;
    size_t pick = g_cg_time_count;
    for (size_t i = 0; i < g_cg_time_count; i++) {
      if (g_cg_times[i].ticks > best) {
        best = g_cg_times[i].ticks;
        pick = i;
      }
    }
    if (pick == g_cg_time_count) {
      break;
    }
    fprintf(stderr, "  %-34s %12.0f  (%llu runs)\n", g_cg_times[pick].name,
            g_cg_times[pick].ticks, g_cg_times[pick].runs);
    g_cg_times[pick].ticks = -2.0;
  }
}

static int code_generator_binary_track_debug_range(
    CodeGenerator *generator, IRFunction *ir_function,
    BinaryFunctionContext *context) {
  if (!generator->debug_info || (!generator->generate_stack_trace_support &&
                                 !generator->generate_crash_report &&
                                 !generator->generate_debug_info)) {
    return 1;
  }
  context->runtime_end_label =
      code_generator_generate_label(generator, "mettledbg_func_end");
  if (!context->runtime_end_label) {
    code_generator_set_error(generator,
                             "Out of memory while tracking function debug "
                             "range in '%s'",
                             ir_function->name);
    return 0;
  }
  code_generator_add_runtime_function_mapping(
      generator, ir_function->name, ir_function->name,
      context->runtime_end_label,
      ir_function->location.line, ir_function->location.column,
      code_generator_runtime_filename(generator,
                                      ir_function->location.filename));
  return 1;
}

static int binary_bind_current_function(CodeGenerator *generator,
                                        const IRFunction *ir_function) {
  free(generator->current_function_name);
  generator->current_function_name = NULL;
  if (ir_function->name) {
    generator->current_function_name = strdup(ir_function->name);
    if (!generator->current_function_name) {
      code_generator_set_error(generator,
                               "Out of memory while tracking function name");
      return 0;
    }
  }
  generator->last_runtime_location_line = 0;
  generator->last_runtime_location_column = 0;
  return 1;
}

static int binary_emit_function_code(CodeGenerator *generator,
                                     IRFunction *ir_function,
                                     BinaryFunctionContext *context) {
  double started;

  if (ir_function->is_naked) {
    return code_generator_emit_binary_naked_function(generator, ir_function,
                                                     context);
  }
  if (mtlc_target()->arch == MTLC_TARGET_ARCH_X86_16 ||
      mtlc_target()->arch == MTLC_TARGET_ARCH_X86_32) {
    return code_generator_emit_binary_function_x86_16(generator, ir_function,
                                                      context);
  }
  started = cg_time_begin();
  if (!code_generator_binary_emit_function_via_mir(generator, ir_function,
                                                   context)) {
    return 0;
  }
  cg_time_end("emit_function_via_mir", started);
  return 1;
}

static size_t binary_function_text_section(
    BinaryEmitter *emitter, const IRFunction *ir_function,
    const BinaryFunctionContext *context) {
  const char *text_name = ".text";
  char granular_name[512];
  uint32_t characteristics = 0;
  int coff = emitter->target_format == BINARY_TARGET_FORMAT_COFF_WIN64;
  int granular = coff ||
                 emitter->target_format == BINARY_TARGET_FORMAT_ELF_X64;

  if (granular && emitter->section_count < 60000u &&
      strlen(ir_function->name) + 7u <= sizeof(granular_name)) {
    snprintf(granular_name, sizeof(granular_name),
             coff ? ".text$%s" : ".text.%s", ir_function->name);
    text_name = granular_name;
    if (coff && context->wants_wide_loop_alignment) {
      characteristics = 0x60000020u | 0x00700000u;
    }
  }
  return binary_emitter_get_or_create_section(emitter, text_name,
                                              BINARY_SECTION_TEXT,
                                              characteristics,
                                              granular &&
                                                      ir_function->alignment >
                                                          BINARY_TEXT_SECTION_ALIGNMENT
                                                  ? (size_t)ir_function->alignment
                                                  : BINARY_TEXT_SECTION_ALIGNMENT);
}

static BinarySymbolBinding binary_function_symbol_binding(
    CodeGenerator *generator, const IRFunction *ir_function) {
  int reachable_by_name =
      !generator->whole_program ||
      code_generator_binary_function_is_abi_public(generator,
                                                   ir_function->name) ||
      ir_function->is_kernel || ir_function->is_swappable ||
      generator->generate_stack_trace_support || generator->debug_hooks;
  return reachable_by_name ? BINARY_SYMBOL_GLOBAL : BINARY_SYMBOL_LOCAL;
}

static int binary_function_is_live(CodeGenerator *generator,
                                   const IRFunction *ir_function) {
  return generator->live &&
         (generator->binary_emitter->target_format ==
              BINARY_TARGET_FORMAT_COFF_WIN64 ||
          generator->binary_emitter->target_format ==
              BINARY_TARGET_FORMAT_ELF_X64) &&
         !ir_function->is_kernel && !ir_function->is_naked &&
         !ir_function->is_interrupt && !ir_function->is_rule;
}

static void binary_live_signature_text(uint64_t *hash, const char *text) {
  const char *at = text ? text : "";
  do {
    *hash ^= (unsigned char)*at;
    *hash *= 1099511628211ULL;
  } while (*at++);
}

static uint64_t binary_live_signature(const IRFunction *ir_function) {
  uint64_t hash = 1469598103934665603ULL;
  hash ^= (uint64_t)ir_function->parameter_count;
  hash *= 1099511628211ULL;
  for (size_t i = 0; i < ir_function->parameter_count; i++) {
    binary_live_signature_text(
        &hash, ir_function->parameter_types ? ir_function->parameter_types[i]
                                            : NULL);
  }
  binary_live_signature_text(&hash, ir_function->return_type_name);
  return hash;
}

static int binary_append_live_entry(CodeGenerator *generator,
                                    BinaryEmitter *emitter,
                                    const IRFunction *ir_function,
                                    size_t text_section, const char *body_name,
                                    size_t alignment, size_t code_size) {
  static const unsigned char filler[64] = {
      0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
      0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
      0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
      0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
      0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
      0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC};
  unsigned char entry[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                             0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};
  uint64_t signature = binary_live_signature(ir_function);
  BinarySection *section = binary_emitter_get_section(emitter, text_section);
  size_t start = 0;
  size_t code_start = 0;

  if (!section || alignment == 0u || alignment > sizeof(filler)) {
    code_generator_set_error(generator, "Cannot place the live entry of '%s'",
                             ir_function->name);
    return 0;
  }
  start = section->size;
  code_start = (start + 16u + alignment - 1u) / alignment * alignment;
  for (size_t i = 0; i < 8u; i++) {
    entry[i] = (unsigned char)(signature >> (8u * i));
  }
  if ((code_start - 16u > start &&
       !binary_emitter_append_bytes(emitter, text_section, filler,
                                    code_start - 16u - start, NULL)) ||
      !binary_emitter_append_bytes(emitter, text_section, entry, sizeof(entry),
                                   NULL) ||
      !binary_emitter_define_symbol(emitter, ir_function->name,
                                    BINARY_SYMBOL_GLOBAL, text_section,
                                    code_start - 8u, code_size + 8u) ||
      !binary_emitter_define_symbol(emitter, body_name, BINARY_SYMBOL_GLOBAL,
                                    text_section, code_start - 8u,
                                    code_size + 8u)) {
    return code_generator_binary_emitter_error(generator, emitter,
                                               "Failed to emit a live entry");
  }
  return 1;
}

static int binary_record_function_relocations(
    CodeGenerator *generator, BinaryEmitter *emitter,
    const BinaryFunctionContext *context, size_t text_section,
    size_t function_offset, int label_base) {
  char resolved[BINARY_JOB_LABEL_SIZE];

  for (size_t i = 0; i < context->asm_relocations.count; i++) {
    const BinaryAsmRelocation *relocation = &context->asm_relocations.items[i];
    if (!binary_emitter_add_relocation(
            emitter, text_section, function_offset + relocation->offset,
            (BinaryRelocationKind)relocation->kind, relocation->symbol_name,
            relocation->addend)) {
      return code_generator_binary_emitter_error(generator, emitter,
                                   "Failed to record an asm relocation");
    }
  }
  for (size_t i = 0; i < context->call_relocations.count; i++) {
    const BinaryCallRelocation *relocation =
        &context->call_relocations.items[i];
    if (!binary_emitter_add_relocation(
            emitter, text_section,
            function_offset + relocation->displacement_offset,
            BINARY_RELOCATION_REL32,
            binary_job_label_resolve(relocation->symbol_name, label_base,
                                     resolved, sizeof(resolved)),
            0)) {
      return code_generator_binary_emitter_error(generator, emitter,
                                   "Failed to record function relocation");
    }
  }
  return 1;
}

static int binary_append_function(CodeGenerator *generator,
                                  IRFunction *ir_function,
                                  BinaryFunctionContext *context,
                                  int label_base) {
  BinaryEmitter *emitter = code_generator_get_binary_emitter(generator);
  BinarySection *section = NULL;
  size_t text_section = 0;
  size_t function_offset = 0;
  const char *symbol_name = ir_function->name;
  char body_name[512];
  BinarySymbolBinding binding = BINARY_SYMBOL_LOCAL;
  int live_entry = 0;

  if (!emitter) {
    code_generator_set_error(generator, "Binary emitter is not initialized");
    return 0;
  }
  if (ir_function->alignment > 8192u &&
      emitter->target_format == BINARY_TARGET_FORMAT_COFF_WIN64) {
    generator->has_user_error = 1;
    code_generator_set_error(generator,
                             "'%s' is aligned to %llu bytes, and a Windows "
                             "object aligns a function to 8192 at most",
                             ir_function->name, ir_function->alignment);
    return 0;
  }
  text_section = binary_function_text_section(emitter, ir_function, context);
  if (text_section == (size_t)-1) {
    return code_generator_binary_emitter_error(generator, emitter,
                                 "Failed to create .text section");
  }
  binding = generator->live
                ? BINARY_SYMBOL_GLOBAL
                : binary_function_symbol_binding(generator, ir_function);
  live_entry = binary_function_is_live(generator, ir_function);
  if (live_entry) {
    if (snprintf(body_name, sizeof(body_name), "%s$body", ir_function->name) >=
        (int)sizeof(body_name)) {
      code_generator_set_error(generator, "Live body name too long for '%s'",
                               ir_function->name);
      return 0;
    }
    if (!binary_append_live_entry(generator, emitter, ir_function,
                                  text_section, body_name,
                                  context->wants_wide_loop_alignment
                                      ? (size_t)BINARY_FUNCTION_LINE_ALIGN
                                      : (size_t)BINARY_TEXT_SECTION_ALIGNMENT,
                                  context->code.size)) {
      return 0;
    }
  }
  if (!binary_emitter_align_section(emitter, text_section,
                                    context->wants_wide_loop_alignment
                                        ? (int)BINARY_FUNCTION_LINE_ALIGN
                                        : BINARY_TEXT_SECTION_ALIGNMENT,
                                    0x90)) {
    return code_generator_binary_emitter_error(generator, emitter,
                                 "Failed to align .text section");
  }
  section = binary_emitter_get_section(emitter, text_section);
  if (!section) {
    code_generator_set_error(generator, "Failed to access .text section");
    return 0;
  }
  function_offset = section->size;
  if ((!live_entry &&
       !binary_emitter_define_symbol(emitter, symbol_name, binding,
                                     text_section, function_offset,
                                     context->code.size)) ||
      !binary_emitter_append_bytes(emitter, text_section, context->code.data,
                                   context->code.size, NULL)) {
    return code_generator_binary_emitter_error(generator, emitter,
                                 "Failed to emit function machine code");
  }
  if (!binary_record_function_relocations(generator, emitter, context,
                                          text_section, function_offset,
                                          label_base)) {
    return 0;
  }
  return code_generator_binary_export_debug_symbols(
      generator, context, text_section, function_offset, context->code.size,
      label_base);
}

typedef struct {
  CodeGenerator generator;
  BinaryFunctionContext context;
  BinaryDeferred deferred;
  IRFunction *function;
  unsigned stage;
  size_t position;
  int label_start;
  int prepared;
  int ok;
} BinaryFunctionJob;

typedef struct {
  BinaryDeferred deferred;
  char *error_message;
  int has_user_error;
  int ok;
} BinaryFunctionPrep;

static void binary_function_prepare(CodeGenerator *generator,
                                    IRFunction *ir_function,
                                    BinaryFunctionPrep *prep) {
  CodeGenerator scratch = *generator;

  scratch.deferred = &prep->deferred;
  scratch.current_function_name = NULL;
  scratch.error_message = NULL;
  scratch.has_error = 0;
  scratch.has_user_error = 0;
  prep->ok = code_generator_binary_validate_signature(&scratch, ir_function);
  if (prep->ok && (!mir_materialize_constant_callees(ir_function) ||
                   !mir_route_global_call_results(&scratch, ir_function))) {
    code_generator_set_error(&scratch,
                             "Out of memory while routing call results in "
                             "'%s'",
                             ir_function->name);
    prep->ok = 0;
  }
  if (scratch.current_label_id != generator->current_label_id) {
    mettle_compiler_ice("a label was made while preparing a function");
  }
  prep->error_message = scratch.error_message;
  prep->has_user_error = scratch.has_user_error;
  free(scratch.current_function_name);
}

static void binary_function_prep_close(BinaryFunctionPrep *prep) {
  binary_deferred_destroy(&prep->deferred);
  free(prep->error_message);
  prep->error_message = NULL;
}

static BinaryFunctionJob *binary_function_job_open(CodeGenerator *generator,
                                                   IRFunction *ir_function,
                                                   unsigned stage,
                                                   size_t position,
                                                   int job_labels,
                                                   BinaryFunctionPrep *prep) {
  BinaryFunctionJob *job = calloc(1, sizeof(BinaryFunctionJob));
  if (!job) {
    return NULL;
  }
  job->generator = *generator;
  job->generator.deferred = &job->deferred;
  job->generator.job_labels = job_labels;
  job->generator.current_label_id =
      job_labels ? 0 : generator->current_label_id;
  job->generator.current_function_name = NULL;
  job->generator.error_message = prep->error_message;
  job->generator.has_error = prep->ok ? 0 : 1;
  job->generator.has_user_error = prep->has_user_error;
  job->deferred = prep->deferred;
  memset(prep, 0, sizeof(*prep));
  job->label_start = job->generator.current_label_id;
  job->function = ir_function;
  job->stage = stage;
  job->position = position;
  return job;
}

static void binary_function_job_close(BinaryFunctionJob *job) {
  if (!job) {
    return;
  }
  if (job->prepared) {
    binary_function_context_destroy(&job->context);
  }
  binary_deferred_destroy(&job->deferred);
  free(job->generator.current_function_name);
  free(job->generator.error_message);
  free(job);
}

static int binary_function_job_generate(BinaryFunctionJob *job) {
  CodeGenerator *generator = &job->generator;
  IRFunction *ir_function = job->function;
  double started;

  if (generator->has_error) {
    return 0;
  }
  ir_function_freeze_declarations(ir_function);

  started = cg_time_begin();
  if (!code_generator_binary_prepare_function_context(generator, ir_function,
                                                      &job->context)) {
    return 0;
  }
  cg_time_end("prepare_function_context", started);
  job->prepared = 1;

  return binary_bind_current_function(generator, ir_function) &&
         code_generator_binary_track_debug_range(generator, ir_function,
                                                 &job->context) &&
         binary_emit_function_code(generator, ir_function, &job->context);
}

static void binary_function_job_run(BinaryFunctionJob *job) {
  mettle_function_job_enter(job->stage, job->position);
  job->ok = binary_function_job_generate(job);
  mettle_function_job_leave();
}

static int binary_function_job_merge(CodeGenerator *generator,
                                     BinaryFunctionJob *job) {
  int label_base = generator->current_label_id;
  double started;
  int ok;

  if (!binary_bind_current_function(generator, job->function) ||
      !code_generator_binary_replay_deferred(generator, &job->deferred,
                                             label_base)) {
    return 0;
  }
  generator->has_user_error |= job->generator.has_user_error;
  if (!job->ok) {
    code_generator_set_error(generator, "%s",
                             job->generator.error_message
                                 ? job->generator.error_message
                                 : "Code generation failed");
    return 0;
  }
  started = cg_time_begin();
  ok = binary_append_function(generator, job->function, &job->context,
                              label_base);
  cg_time_end("shared append", started);
  generator->current_label_id =
      label_base + job->generator.current_label_id - job->label_start;
  return ok;
}

static int binary_function_has_job(const IRFunction *ir_function) {
  return ir_function && !ir_function->is_rule;
}

typedef struct {
  CodeGenerator *generator;
  const size_t *emit_order;
  BinaryFunctionJob **jobs;
  BinaryFunctionPrep *preps;
  void *ambient;
  unsigned stage;
  int ordered;
} BinaryJobSet;

static IRFunction *binary_job_set_function(const BinaryJobSet *set,
                                           size_t position) {
  const IRProgram *program = set->generator->ir_program;
  return program->functions[set->emit_order ? set->emit_order[position]
                                            : position];
}

static void binary_job_set_run(void *context, size_t position) {
  BinaryJobSet *set = context;
  IRFunction *ir_function = binary_job_set_function(set, position);

  if (!binary_function_has_job(ir_function)) {
    return;
  }
  if (set->ordered) {
    set->generator->binary_emitter->frozen = 1;
  }
  set->jobs[position] = binary_function_job_open(
      set->generator, ir_function, set->stage, position, !set->ordered,
      &set->preps[position]);
  if (set->jobs[position]) {
    binary_function_job_run(set->jobs[position]);
  }
}

static int binary_job_set_finish(void *context, size_t position, int keep) {
  BinaryJobSet *set = context;
  BinaryFunctionJob *job = set->jobs[position];
  int ok = 1;

  set->generator->binary_emitter->frozen = 0;
  if (!job) {
    if (keep && binary_function_has_job(binary_job_set_function(set, position))) {
      code_generator_set_error(set->generator,
                               "Out of memory while opening a function job");
      return 0;
    }
    return 1;
  }
  if (keep) {
    ok = binary_function_job_merge(set->generator, job);
  }
  binary_function_job_close(job);
  set->jobs[position] = NULL;
  return ok;
}

static void binary_job_set_thread(void *context) {
  BinaryJobSet *set = context;
  ir_optimize_ambient_adopt(set->ambient);
  ir_operand_writes_enter_thread();
}

static void binary_job_set_leave(void *context) {
  (void)context;
  binary_ir_function_index_reset();
  ir_optimize_thread_caches_release();
}

static void binary_job_set_prepare(BinaryJobSet *set, size_t function_count) {
  unsigned stage = ++set->generator->ir_program->name_stage;

  set->generator->binary_emitter->frozen = 1;
  for (size_t k = 0; k < function_count; k++) {
    IRFunction *ir_function = binary_job_set_function(set, k);
    if (!binary_function_has_job(ir_function)) {
      continue;
    }
    mettle_function_job_enter(stage, k);
    binary_function_prepare(set->generator, ir_function, &set->preps[k]);
    mettle_function_job_leave();
  }
  set->generator->binary_emitter->frozen = 0;
}

static int binary_jobs_need_order(const CodeGenerator *generator) {
  return cg_time_enabled() || mir_annotate_enabled() || generator->live ||
         generator->debug_hooks || generator->profile_runtime ||
         mir_external_allocator_name() != NULL || ir_machine_collecting() ||
         ir_optimize_explaining();
}

static int binary_emit_functions(CodeGenerator *generator,
                                 const size_t *emit_order,
                                 size_t function_count) {
  BinaryJobSet set = {0};
  MettleFunctionJobs jobs = {0};
  size_t *sizes = malloc((function_count + 1u) * sizeof(size_t));
  int ok = 0;

  set.generator = generator;
  set.emit_order = emit_order;
  set.jobs = calloc(function_count + 1u, sizeof(*set.jobs));
  set.preps = calloc(function_count + 1u, sizeof(*set.preps));
  set.stage = ++generator->ir_program->name_stage;
  if (sizes && set.jobs && set.preps) {
    binary_job_set_prepare(&set, function_count);
    for (size_t k = 0; k < function_count; k++) {
      const IRFunction *ir_function = binary_job_set_function(&set, k);
      sizes[k] = ir_function ? ir_function->instruction_count : 0u;
    }
    jobs.count = function_count;
    jobs.sizes = sizes;
    jobs.run = binary_job_set_run;
    jobs.finish = binary_job_set_finish;
    jobs.enter_thread = binary_job_set_thread;
    jobs.leave_thread = binary_job_set_leave;
    jobs.context = &set;
    jobs.in_order = binary_jobs_need_order(generator);
    set.ordered = mettle_function_jobs_ordered(&jobs);
    set.ambient = ir_optimize_ambient_snapshot();
    code_generator_fill_symbol_views(generator);
    (void)binary_ir_function_index_ensure(generator->ir_program);
    (void)ir_program_global_address_taken(generator->ir_program, "");
    generator->binary_emitter->frozen = !set.ordered;
    ok = mettle_function_jobs_run(&jobs);
    generator->binary_emitter->frozen = 0;
    ir_operand_writes_leave_stage();
    free(set.ambient);
    for (size_t k = 0; k < function_count; k++) {
      binary_function_prep_close(&set.preps[k]);
    }
  }
  if (!ok && !generator->has_error) {
    code_generator_set_error(generator,
                             "Out of memory while running function jobs");
  }
  free(set.preps);
  free(set.jobs);
  free(sizes);
  return ok;
}

static size_t *code_generator_binary_pgo_emit_order(
    CodeGenerator *generator, size_t function_count) {
  size_t *emit_order = NULL;

if (ir_pgo_enabled() && function_count > 1) {
  emit_order = (size_t *)malloc(function_count * sizeof(size_t));
  long long *heat = (long long *)malloc(function_count * sizeof(long long));
  if (emit_order && heat) {
    for (size_t i = 0; i < function_count; i++) {
      emit_order[i] = i;
      IRFunction *fn = generator->ir_program->functions[i];
      heat[i] = (fn && fn->name && strcmp(fn->name, "main") == 0)
                    ? LLONG_MAX
                    : (fn && fn->name ? ir_pgo_callee_calls(fn->name) : 0);
    }
    for (size_t i = 1; i < function_count; i++) {
      size_t slot = emit_order[i];
      long long h = heat[i];
      size_t j = i;
      while (j > 0 && heat[j - 1] < h) {
        emit_order[j] = emit_order[j - 1];
        heat[j] = heat[j - 1];
        j--;
      }
      emit_order[j] = slot;
      heat[j] = h;
    }
  } else {
    free(emit_order);
    emit_order = NULL;
  }
  free(heat);
}
  return emit_order;
}

int code_generator_generate_program_binary_object(CodeGenerator *generator) {
  if (!generator) {
    return 0;
  }
  if (!generator->ir_program) {
    code_generator_set_error(generator,
                             "IR program not attached to code generator");
    return 0;
  }
  code_generator_binary_select_abi(generator->binary_emitter->target_format);

  binary_emitter_reset(generator->binary_emitter);

  binary_global_const_table_reset();
  binary_ir_function_index_reset();
  if (!code_generator_binary_collect_global_constants(generator)) {
    return 0;
  }

  if (!code_generator_declare_binary_externs(generator)) {
    return 0;
  }

  size_t function_count = generator->ir_program->function_count;
  size_t *emit_order =
      code_generator_binary_pgo_emit_order(generator, function_count);

  if (!binary_emit_functions(generator, emit_order, function_count)) {
    free(emit_order);
    return 0;
  }
  free(emit_order);
  cg_time_report();

  for (size_t i = 0; i < generator->ir_program->module_symbol_count; i++) {
    const IRModuleSymbol *sym = &generator->ir_program->module_symbols[i];
    if (sym->kind != IR_MODSYM_VARIABLE || sym->is_extern) {
      continue;
    }
    if (!code_generator_emit_binary_global_variable(generator, sym)) {
      return 0;
    }
  }

  if ((generator->profile_runtime || generator->debug_hooks) &&
      !code_generator_binary_emit_profile_tables(generator)) {
    return 0;
  }

  if ((generator->generate_stack_trace_support ||
       generator->generate_crash_report) &&
      !code_generator_binary_emit_runtime_debug_tables(generator)) {
    return 0;
  }

  if ((generator->generate_stack_trace_support ||
       generator->generate_crash_report) &&
      !code_generator_binary_emit_crash_startup(generator)) {
    return 0;
  }

  if ((generator->generate_stack_trace_support ||
       generator->generate_crash_report || generator->profile_runtime) &&
      !code_generator_binary_emit_elf_runtime_hooks(generator)) {
    return 0;
  }

  if (generator->generate_debug_info &&
      !code_generator_binary_emit_dwarf_debug_sections(generator)) {
    return 0;
  }

  int ok = generator->has_error ? 0 : 1;
  binary_global_const_table_reset();
  binary_ir_function_index_reset();
  return ok;
}
