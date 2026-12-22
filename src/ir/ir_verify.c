#include "ir_verify.h"
#include "ir_interp.h"
#include "ir_smt.h"
#include "../common.h"
#include "optimizer/ir_optimize_internal.h"
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <io.h>
#define IRV_ISATTY _isatty
#define IRV_FILENO _fileno
#else
#include <unistd.h>
#define IRV_ISATTY isatty
#define IRV_FILENO fileno
#endif

#define IRV_INPUT_RUNS 6
#define IRV_FUEL_PER_RUN 400000LL
#define IRV_HEAP_LIMIT (256LL << 20)
#define IRV_MAX_PARAMS 12
#define IRV_MAX_FN_INSNS 20000
#define IRV_MAX_QUARANTINE 256
#define IRV_MAX_SKIP_NOTES 12

typedef struct {
  char *function_name;
  char *pass_name;
} IRVQuarantine;

typedef struct {
  char *function_name;
  char *reason;
} IRVSkipNote;

static int g_enabled = 0;
static int g_default_mode = 0;
static int g_in_stage = 0;
static MTLC_THREAD_LOCAL IRProgram *g_program = NULL;
static int g_active = 0;

void ir_verify_forget_program(const IRProgram *program) {
  if (g_program == program) {
    g_program = NULL;
  }
}

static int irv_stats_enabled(void) {
  static MTLC_THREAD_LOCAL int cached = -1;
  if (cached < 0) {
    const char *spec = getenv("METTLE_VERIFY_STATS");
    cached = (spec && spec[0] && strcmp(spec, "0") != 0) ? 1 : 0;
  }
  return cached;
}
static int irv_stats_level(void) {
  static MTLC_THREAD_LOCAL int cached = -1;
  if (cached < 0) {
    const char *spec = getenv("METTLE_VERIFY_STATS");
    cached = spec ? atoi(spec) : 0;
  }
  return cached;
}
static double g_ms_snapshot, g_ms_before, g_ms_after, g_ms_setup;
static long long g_n_snapshot, g_n_before, g_n_after;
static long long g_n_snap_hits;
static double irv_now_ms(void) {
  return mettle_now_ms();
}

static void irv_take_cache_clear(void);

static long long g_apps_checked = 0;
static long long g_apps_validated = 0;
static long long g_apps_unverifiable = 0;
static long long g_apps_no_input = 0;
static long long g_apps_proved = 0;
static long long g_apps_smt_unconfirmed = 0;
static char g_smt_reasons[24][96];
static long long g_smt_reason_counts[24];
static size_t g_smt_reason_count = 0;

static void irv_note_smt_reason(const char *why) {
  char key[96];
  snprintf(key, sizeof(key), "%s", why && why[0] ? why : "unknown");
  for (size_t i = 0; i < g_smt_reason_count; i++) {
    if (strcmp(g_smt_reasons[i], key) == 0) {
      g_smt_reason_counts[i]++;
      return;
    }
  }
  if (g_smt_reason_count < 24) {
    snprintf(g_smt_reasons[g_smt_reason_count], 96, "%s", key);
    g_smt_reason_counts[g_smt_reason_count++] = 1;
  }
}
static long long g_divergences = 0;
static IRVQuarantine g_quarantine[IRV_MAX_QUARANTINE];
static size_t g_quarantine_count = 0;
static IRVSkipNote g_skip_notes[IRV_MAX_SKIP_NOTES];
static size_t g_skip_note_count = 0;
static int g_sabotage_fired = 0;
static int g_sabotage_pending = 0;

void ir_verify_set_enabled(int enabled) {
  g_enabled = enabled;
  g_default_mode = 0;
}

void ir_verify_set_default(int enabled) {
  g_enabled = enabled;
  g_default_mode = enabled;
}

int ir_verify_default_mode(void) { return g_enabled && g_default_mode; }
int ir_verify_enabled(void) { return g_enabled; }
int ir_verify_divergence_count(void) { return (int)g_divergences; }

int ir_verify_input_run_count(void) { return IRV_INPUT_RUNS; }

static int g_last_input_runs = IRV_INPUT_RUNS;

int ir_verify_last_input_run_count(void) { return g_last_input_runs; }

static int irv_color(void) {
  static MTLC_THREAD_LOCAL int cached = -1;
  if (cached < 0) {
    const char *no_color = getenv("NO_COLOR");
    cached = (!no_color || !no_color[0]) && IRV_ISATTY(IRV_FILENO(stderr));
  }
  return cached;
}

void ir_verify_begin_program(IRProgram *program) {
  if (!g_enabled) {
    return;
  }
  irv_take_cache_clear();
  g_program = program;
  g_active = 1;
  g_apps_checked = 0;
  g_apps_validated = 0;
  g_apps_unverifiable = 0;
  g_apps_no_input = 0;
  g_apps_proved = 0;
  g_apps_smt_unconfirmed = 0;
  g_divergences = 0;
  g_sabotage_fired = 0;
  g_sabotage_pending = 0;
  for (size_t i = 0; i < g_quarantine_count; i++) {
    free(g_quarantine[i].function_name);
    free(g_quarantine[i].pass_name);
  }
  g_quarantine_count = 0;
  for (size_t i = 0; i < g_skip_note_count; i++) {
    free(g_skip_notes[i].function_name);
    free(g_skip_notes[i].reason);
  }
  g_skip_note_count = 0;
}

static void irv_note_skip(const IRFunction *function, const char *reason) {
  if (!function || !function->name || !reason) {
    return;
  }
  for (size_t i = 0; i < g_skip_note_count; i++) {
    if (strcmp(g_skip_notes[i].function_name, function->name) == 0) {
      return;
    }
  }
  if (g_skip_note_count >= IRV_MAX_SKIP_NOTES) {
    return;
  }
  g_skip_notes[g_skip_note_count].function_name = mettle_strdup(function->name);
  g_skip_notes[g_skip_note_count].reason = mettle_strdup(reason);
  if (g_skip_notes[g_skip_note_count].function_name &&
      g_skip_notes[g_skip_note_count].reason) {
    g_skip_note_count++;
  } else {
    free(g_skip_notes[g_skip_note_count].function_name);
    free(g_skip_notes[g_skip_note_count].reason);
  }
}

int ir_verify_pass_quarantined(const IRFunction *function,
                               const char *pass_name) {
  if (!g_active || !function || !function->name || !pass_name) {
    return 0;
  }
  for (size_t i = 0; i < g_quarantine_count; i++) {
    if (strcmp(g_quarantine[i].function_name, function->name) == 0 &&
        strcmp(g_quarantine[i].pass_name, pass_name) == 0) {
      return 1;
    }
  }
  return 0;
}

static void irv_quarantine_add(const IRFunction *function,
                               const char *pass_name) {
  if (g_quarantine_count >= IRV_MAX_QUARANTINE || !function->name) {
    return;
  }
  g_quarantine[g_quarantine_count].function_name =
      mettle_strdup(function->name);
  g_quarantine[g_quarantine_count].pass_name = mettle_strdup(pass_name);
  if (g_quarantine[g_quarantine_count].function_name &&
      g_quarantine[g_quarantine_count].pass_name) {
    g_quarantine_count++;
  } else {
    free(g_quarantine[g_quarantine_count].function_name);
    free(g_quarantine[g_quarantine_count].pass_name);
  }
}

struct IRVerifySnapshot {
  IRInstruction *instructions;
  size_t instruction_count;
  int cache_owned;
};

static int irv_instruction_deep_copy(IRInstruction *dst,
                                     const IRInstruction *src) {
  *dst = *src;
  dst->tensor = NULL;
  if (!ir_instruction_tensor_copy(dst, src)) {
    return 0;
  }
  dst->dest = ir_operand_copy(&src->dest);
  dst->lhs = ir_operand_copy(&src->lhs);
  dst->rhs = ir_operand_copy(&src->rhs);
  dst->text = src->text ? mettle_strdup(src->text) : NULL;
  dst->arguments = NULL;
  dst->argument_types = NULL;
  dst->argument_count = 0;
  if (src->text && !dst->text) {
    return 0;
  }
  if (src->argument_count > 0 && src->arguments) {
    dst->arguments =
        (IROperand *)calloc(src->argument_count, sizeof(IROperand));
    if (!dst->arguments) {
      return 0;
    }
    for (size_t i = 0; i < src->argument_count; i++) {
      dst->arguments[i] = ir_operand_copy(&src->arguments[i]);
    }
    dst->argument_count = src->argument_count;
  }
  if (src->argument_types && src->argument_count > 0) {
    dst->argument_types =
        malloc(src->argument_count * sizeof(*dst->argument_types));
    if (!dst->argument_types) {
      return 0;
    }
    memcpy(dst->argument_types, src->argument_types,
           src->argument_count * sizeof(*dst->argument_types));
  }
  return 1;
}

static void irv_instructions_free(IRInstruction *instructions, size_t count) {
  if (!instructions) {
    return;
  }
  for (size_t i = 0; i < count; i++) {
    ir_instruction_destroy_storage(&instructions[i]);
  }
  free(instructions);
}

static IRVerifySnapshot *irv_snapshot_capture_inner(IRFunction *function);

static struct {
  const IRFunction *fn;
  IRVerifySnapshot *snap;
} g_take_cache;

static int irv_operand_matches(const IROperand *a, const IROperand *b) {
  if (a->kind != b->kind || a->int_value != b->int_value ||
      a->float_bits != b->float_bits) {
    return 0;
  }
  if (a->kind == IR_OPERAND_FLOAT &&
      memcmp(&a->float_value, &b->float_value, sizeof(double)) != 0) {
    return 0;
  }
  if ((a->name == NULL) != (b->name == NULL)) {
    return 0;
  }
  return !a->name || strcmp(a->name, b->name) == 0;
}

static int irv_snapshot_matches(const IRFunction *function,
                                const IRVerifySnapshot *snapshot) {
  if (!snapshot || snapshot->instruction_count != function->instruction_count) {
    return 0;
  }
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *a = &function->instructions[i];
    const IRInstruction *b = &snapshot->instructions[i];
    if (a->op != b->op || a->intrinsic != b->intrinsic ||
        a->address_space != b->address_space ||
        a->memory_order != b->memory_order ||
        a->failure_memory_order != b->failure_memory_order ||
        a->memory_scope != b->memory_scope ||
        a->memory_regions != b->memory_regions ||
        a->async_copy_element_count != b->async_copy_element_count ||
        a->async_copy_transaction_bytes != b->async_copy_transaction_bytes ||
        a->async_copy_pending_groups != b->async_copy_pending_groups ||
        a->async_copy_cache != b->async_copy_cache ||
        a->async_copy_generated != b->async_copy_generated ||
        memcmp(&IR_TENSOR_TRANSFER(a), &IR_TENSOR_TRANSFER(b),
               sizeof(IR_TENSOR_TRANSFER(a))) != 0 ||
        a->tensor_transfer_has_prepared_view !=
            b->tensor_transfer_has_prepared_view ||
        memcmp(&IR_TENSOR_MMA(a), &IR_TENSOR_MMA(b),
               sizeof(IR_TENSOR_MMA(a))) != 0 ||
        memcmp(&IR_TENSOR_EPILOGUE(a), &IR_TENSOR_EPILOGUE(b),
               sizeof(IR_TENSOR_EPILOGUE(a))) != 0 ||
        a->tensor_mma_count != b->tensor_mma_count ||
        a->tensor_residency_id != b->tensor_residency_id ||
        a->tensor_residency_role != b->tensor_residency_role ||
        a->tensor_residency_scope != b->tensor_residency_scope ||
        a->is_float != b->is_float ||
        a->float_bits != b->float_bits || a->is_unsigned != b->is_unsigned ||
        a->argument_count != b->argument_count) {
      return 0;
    }
    if ((a->text == NULL) != (b->text == NULL) ||
        (a->text && strcmp(a->text, b->text) != 0)) {
      return 0;
    }
    if (!irv_operand_matches(&a->dest, &b->dest) ||
        !irv_operand_matches(&a->lhs, &b->lhs) ||
        !irv_operand_matches(&a->rhs, &b->rhs)) {
      return 0;
    }
    for (size_t j = 0; j < a->argument_count; j++) {
      if (!irv_operand_matches(&a->arguments[j], &b->arguments[j])) {
        return 0;
      }
    }
  }
  return 1;
}

static void irv_take_cache_clear(void) {
  if (g_take_cache.snap) {
    g_take_cache.snap->cache_owned = 0;
    ir_verify_snapshot_free(g_take_cache.snap);
  }
  g_take_cache.fn = NULL;
  g_take_cache.snap = NULL;
}

IRVerifySnapshot *ir_verify_snapshot_take(IRFunction *function) {
  if (!g_active || g_in_stage) {
    return NULL;
  }
  if (g_take_cache.fn == function) {
    double t0 = irv_stats_enabled() ? irv_now_ms() : 0.0;
    int hit = irv_snapshot_matches(function, g_take_cache.snap);
    if (irv_stats_enabled()) {
      g_ms_snapshot += irv_now_ms() - t0;
    }
    if (hit) {
      g_n_snap_hits++;
      return g_take_cache.snap;
    }
  }
  irv_take_cache_clear();
  IRVerifySnapshot *snap = ir_verify_snapshot_capture(function);
  if (snap) {
    snap->cache_owned = 1;
    g_take_cache.fn = function;
    g_take_cache.snap = snap;
  }
  return snap;
}

IRVerifySnapshot *ir_verify_snapshot_capture(IRFunction *function) {
  if (!function || function->instruction_count == 0 ||
      function->instruction_count > IRV_MAX_FN_INSNS) {
    return NULL;
  }
  double t0 = irv_stats_enabled() ? irv_now_ms() : 0.0;
  IRVerifySnapshot *result = irv_snapshot_capture_inner(function);
  if (irv_stats_enabled()) {
    g_ms_snapshot += irv_now_ms() - t0;
    g_n_snapshot++;
  }
  return result;
}

static IRVerifySnapshot *irv_snapshot_capture_inner(IRFunction *function) {
  IRVerifySnapshot *snapshot =
      (IRVerifySnapshot *)calloc(1, sizeof(*snapshot));
  if (!snapshot) {
    return NULL;
  }
  snapshot->instructions = (IRInstruction *)calloc(
      function->instruction_count, sizeof(IRInstruction));
  if (!snapshot->instructions) {
    free(snapshot);
    return NULL;
  }
  for (size_t i = 0; i < function->instruction_count; i++) {
    if (!irv_instruction_deep_copy(&snapshot->instructions[i],
                                   &function->instructions[i])) {
      irv_instructions_free(snapshot->instructions, i + 1);
      free(snapshot);
      return NULL;
    }
    snapshot->instruction_count = i + 1;
  }
  return snapshot;
}

void ir_verify_snapshot_free(IRVerifySnapshot *snapshot) {
  if (!snapshot || snapshot->cache_owned) {
    return;
  }
  irv_instructions_free(snapshot->instructions, snapshot->instruction_count);
  free(snapshot);
}

static int irv_restore(IRFunction *function, const IRVerifySnapshot *snapshot) {
  IRInstruction *copy = (IRInstruction *)calloc(snapshot->instruction_count,
                                                sizeof(IRInstruction));
  if (!copy) {
    return 0;
  }
  for (size_t i = 0; i < snapshot->instruction_count; i++) {
    if (!irv_instruction_deep_copy(&copy[i], &snapshot->instructions[i])) {
      irv_instructions_free(copy, i + 1);
      return 0;
    }
  }
  for (size_t i = 0; i < function->instruction_count; i++) {
    ir_instruction_destroy_storage(&function->instructions[i]);
  }
  free(function->instructions);
  function->instructions = copy;
  function->instruction_count = snapshot->instruction_count;
  function->instruction_capacity = snapshot->instruction_count;
  ir_function_clear_cfg(function);
  return 1;
}

int ir_verify_snapshot_restore(IRFunction *function,
                               const IRVerifySnapshot *snapshot) {
  if (!function || !snapshot) {
    return 0;
  }
  return irv_restore(function, snapshot);
}

typedef enum {
  IRV_PARAM_INT,
  IRV_PARAM_FLOAT,
  IRV_PARAM_BUFFER,
  IRV_PARAM_CSTRING,
  IRV_PARAM_STRING,
  IRV_PARAM_AGGREGATE,
  IRV_PARAM_FUNCTION,
  IRV_PARAM_UNSUPPORTED
} IRVParamKind;

typedef struct {
  IRVParamKind kind;
  int elem_size;
  int elem_float;
  const char *type_name;
} IRVParamInfo;

static int irv_aggregate_bytes(const IRProgram *program, const char *type) {
  MtlcType *t = program && type ? ir_program_lookup_type(program, type) : NULL;
  if (!t || t->size == 0 || t->size > 4096) {
    return 0;
  }
  if (t->kind != MTLC_TYPE_STRUCT && t->kind != MTLC_TYPE_ARRAY &&
      t->kind != MTLC_TYPE_TAGGED_ENUM) {
    return 0;
  }
  return (int)t->size;
}

static const char *irv_find_function_named(const IRProgram *program,
                                           const char *want);

static IRVParamInfo irv_classify_param(const IRProgram *program,
                                       const char *type) {
  IRVParamInfo info;
  info.kind = IRV_PARAM_UNSUPPORTED;
  info.elem_size = 1;
  info.elem_float = 0;
  info.type_name = type;
  if (!type) {
    return info;
  }
  if (strncmp(type, "fn(", 3) == 0) {
    if (irv_find_function_named(program, type)) {
      info.kind = IRV_PARAM_FUNCTION;
    }
    return info;
  }
  {
    int agg = irv_aggregate_bytes(program, type);
    if (agg > 0) {
      info.kind = IRV_PARAM_AGGREGATE;
      info.elem_size = agg;
      return info;
    }
  }
  size_t len = strlen(type);
  if (len > 1 && type[len - 1] == '*') {
    char base[24];
    if (len - 1 >= sizeof(base)) {
      return info;
    }
    memcpy(base, type, len - 1);
    base[len - 1] = '\0';
    static const struct { const char *name; int size; int is_float; } ELEMS[] = {
        {"int8", 1, 0},  {"int16", 2, 0},  {"int32", 4, 0},  {"int64", 8, 0},
        {"uint8", 1, 0}, {"uint16", 2, 0}, {"uint32", 4, 0}, {"uint64", 8, 0},
        {"bool", 1, 0},  {"float32", 4, 1}, {"float64", 8, 1},
    };
    for (size_t i = 0; i < sizeof(ELEMS) / sizeof(ELEMS[0]); i++) {
      if (strcmp(base, ELEMS[i].name) == 0) {
        info.kind = IRV_PARAM_BUFFER;
        info.elem_size = ELEMS[i].size;
        info.elem_float = ELEMS[i].is_float;
        return info;
      }
    }
    if (strchr(base, '*') == NULL) {
      int record = irv_aggregate_bytes(program, base);
      info.kind = IRV_PARAM_BUFFER;
      info.elem_size = record > 0 ? record : 8;
      info.elem_float = 0;
      return info;
    }
    return info;
  }
  if (strcmp(type, "float32") == 0 || strcmp(type, "float64") == 0) {
    info.kind = IRV_PARAM_FLOAT;
    return info;
  }
  if (strcmp(type, "string") == 0) {
    info.kind = IRV_PARAM_STRING;
    info.elem_size = 1;
    return info;
  }
  if (strcmp(type, "cstring") == 0 || strcmp(type, "rawptr") == 0) {
    info.kind = IRV_PARAM_CSTRING;
    info.elem_size = 1;
    return info;
  }
  static const char *INTS[] = {"int8",  "int16",  "int32",  "int64", "uint8",
                               "uint16", "uint32", "uint64", "bool"};
  for (size_t i = 0; i < sizeof(INTS) / sizeof(INTS[0]); i++) {
    if (strcmp(type, INTS[i]) == 0) {
      info.kind = IRV_PARAM_INT;
      return info;
    }
  }
  return info;
}

static unsigned int irv_lcg_next(unsigned int *state) {
  *state = *state * 1664525u + 1013904223u;
  return *state;
}

static const long long IRV_BUFFER_ELEMS[IRV_INPUT_RUNS] = {33, 7, 16,
                                                           33, 32, 24};
static long long irv_int_arg(int run, size_t param_index) {
  switch (run) {
  case 0: return 5 + (long long)param_index * 3;
  case 1: return (long long)param_index;
  case 2: return param_index == 0 ? 7 : -2 + (long long)param_index;
  case 3: return param_index <= 1 ? 0 : 33 - (long long)param_index;
  case 4: return 2 + (long long)param_index * 7;
  default: return param_index == 0 ? 1 : 1000 + (long long)param_index * 37;
  }
}
static double irv_float_arg(int run, size_t param_index) {
  switch (run) {
  case 0: return 1.5 + (double)param_index;
  case 1: return 0.0 - (double)param_index * 0.5;
  case 2: return -2.25 + (double)param_index * 1.75;
  case 3: return (double)param_index * 0.125;
  case 4: return 100.5 - (double)param_index * 33.25;
  default: return 0.0001 + (double)param_index * 1e6;
  }
}

static int irv_render_signature(char *out, size_t cap, const char *const *params,
                                size_t param_count, const char *ret) {
  size_t off = 0;
  size_t i = 0;
  int n = snprintf(out, cap, "fn(");
  if (n < 0 || (size_t)n >= cap || !ret) {
    return 0;
  }
  off = (size_t)n;
  for (i = 0; i < param_count; i++) {
    if (!params || !params[i]) {
      return 0;
    }
    n = snprintf(out + off, cap - off, "%s%s", i == 0 ? "" : ",", params[i]);
    if (n < 0 || off + (size_t)n >= cap) {
      return 0;
    }
    off += (size_t)n;
  }
  n = snprintf(out + off, cap - off, ")->%s", ret);
  return n >= 0 && off + (size_t)n < cap;
}

static const char *irv_find_function_named(const IRProgram *program,
                                           const char *want) {
  char sig[192];
  size_t i = 0;
  if (!program || !want) {
    return NULL;
  }
  for (i = 0; i < program->module_symbol_count; i++) {
    const IRModuleSymbol *sym = &program->module_symbols[i];
    const char *pnames[8];
    size_t p = 0;
    if (sym->kind != IR_MODSYM_FUNCTION || !sym->name || sym->param_count > 8 ||
        !sym->return_type || !sym->return_type->name) {
      continue;
    }
    for (p = 0; p < sym->param_count; p++) {
      pnames[p] = (sym->param_types && sym->param_types[p])
                      ? sym->param_types[p]->name
                      : NULL;
    }
    if (irv_render_signature(sig, sizeof(sig), pnames, sym->param_count,
                             sym->return_type->name) &&
        strcmp(sig, want) == 0) {
      return sym->name;
    }
  }
  for (i = 0; i < program->function_count; i++) {
    const IRFunction *fn = program->functions[i];
    size_t p = 0;
    int takes_function = 0;
    if (!fn || !fn->name || !fn->return_type_name || fn->parameter_count > 8) {
      continue;
    }
    for (p = 0; p < fn->parameter_count; p++) {
      if (fn->parameter_types && fn->parameter_types[p] &&
          strncmp(fn->parameter_types[p], "fn(", 3) == 0) {
        takes_function = 1;
      }
    }
    if (takes_function) {
      continue;
    }
    if (irv_render_signature(sig, sizeof(sig),
                             (const char *const *)fn->parameter_types,
                             fn->parameter_count, fn->return_type_name) &&
        strcmp(sig, want) == 0) {
      return fn->name;
    }
  }
  return NULL;
}

static const double IRV_FLOAT_PROBES[] = {0.0,  -0.0, -1.0, 1e-30,
                                          3.0,  -2.5, 1e10, 0.5,
                                          -7.0, 65536.0};
#define IRV_FLOAT_PROBE_COUNT \
  ((int)(sizeof(IRV_FLOAT_PROBES) / sizeof(IRV_FLOAT_PROBES[0])))

static MTLC_THREAD_LOCAL int g_rewrite_exact = 0;

static const double IRV_EXACT_FLOAT_PROBES[] = {
    INFINITY, -INFINITY, NAN,     -0.0,   0.0,     1e20,  -1e20, 1.0,
    DBL_MAX,  -DBL_MAX,  5e-324,  0.1,    3.0,     -2.5,  1e-30, 65536.0,
    0.5,      -7.0,      1e308,   -1e308, 3.4e38f, 1e-45, -1.0,  2.0};
#define IRV_EXACT_FLOAT_PROBE_COUNT \
  ((int)(sizeof(IRV_EXACT_FLOAT_PROBES) / sizeof(IRV_EXACT_FLOAT_PROBES[0])))

void ir_verify_set_exact_floats(int exact) { g_rewrite_exact = exact != 0; }

static double irv_float_probe(int ordinal, size_t p) {
  if (g_rewrite_exact) {
    return IRV_EXACT_FLOAT_PROBES[(ordinal + (int)p) %
                                  IRV_EXACT_FLOAT_PROBE_COUNT];
  }
  return IRV_FLOAT_PROBES[(ordinal + (int)p) % IRV_FLOAT_PROBE_COUNT];
}

static int irv_setup_machine(IRInterpMachine *machine, IRFunction *shape,
                             const IRProgram *program,
                             const IRVParamInfo *params, size_t param_count,
                             int run, IRInterpValue *args,
                             const long long *harvested_values,
                             int probe_ordinal) {
  (void)shape;
  for (size_t p = 0; p < param_count; p++) {
    switch (params[p].kind) {
    case IRV_PARAM_INT:
      args[p].i = harvested_values ? harvested_values[p] : irv_int_arg(run, p);
      args[p].f = 0;
      args[p].is_float = 0;
      break;
    case IRV_PARAM_FLOAT:
      args[p].i = 0;
      args[p].f = probe_ordinal >= 0 ? irv_float_probe(probe_ordinal, p)
                                     : irv_float_arg(run, p);
      args[p].is_float = 1;
      break;
    case IRV_PARAM_CSTRING: {
      long long len = 9 + (long long)run * 4 + (long long)p;
      unsigned char *text = (unsigned char *)malloc((size_t)len + 1);
      if (!text) {
        return 0;
      }
      unsigned int seed = 0xC57131u ^ (unsigned int)(p * 977u + (size_t)run);
      for (long long c = 0; c < len; c++) {
        text[c] = (unsigned char)('a' + irv_lcg_next(&seed) % 26);
      }
      text[len] = '\0';
      unsigned long long addr = ir_interp_add_buffer(machine, text, len + 1);
      free(text);
      if (!addr) {
        return 0;
      }
      args[p].i = (long long)addr;
      args[p].f = 0;
      args[p].is_float = 0;
      break;
    }
    case IRV_PARAM_STRING: {
      long long len = 7 + (long long)run * 3 + (long long)p;
      unsigned char *text = (unsigned char *)malloc((size_t)len);
      if (!text) {
        return 0;
      }
      unsigned int seed = 0x5F3E11u ^ (unsigned int)(p * 613u + (size_t)run);
      for (long long c = 0; c < len; c++) {
        text[c] = (unsigned char)('a' + irv_lcg_next(&seed) % 26);
      }
      unsigned long long text_addr = ir_interp_add_buffer(machine, text, len);
      free(text);
      if (!text_addr) {
        return 0;
      }
      unsigned char record[16];
      unsigned long long length = (unsigned long long)len;
      memcpy(record, &text_addr, 8);
      memcpy(record + 8, &length, 8);
      unsigned long long addr = ir_interp_add_buffer(machine, record, 16);
      if (!addr) {
        return 0;
      }
      args[p].i = (long long)addr;
      args[p].f = 0;
      args[p].is_float = 0;
      break;
    }
    case IRV_PARAM_FUNCTION: {
      const char *target = irv_find_function_named(program, params[p].type_name);
      unsigned long long token =
          target ? ir_interp_function_address(machine, target) : 0;
      if (!token) {
        return 0;
      }
      args[p].i = (long long)token;
      args[p].f = 0;
      args[p].is_float = 0;
      break;
    }
    case IRV_PARAM_AGGREGATE: {
      long long bytes = params[p].elem_size;
      unsigned char *init = (unsigned char *)malloc((size_t)bytes);
      if (!init) {
        return 0;
      }
      unsigned int seed = 0x2545F491u ^ (unsigned int)(p * 7919u) ^
                          (unsigned int)(run * 104729u);
      int wide = run >= IRV_INPUT_RUNS - 2;
      for (long long b = 0; b < bytes; b++) {
        init[b] = wide ? (unsigned char)(irv_lcg_next(&seed) >> 13)
                       : (unsigned char)(irv_lcg_next(&seed) % 24);
      }
      unsigned long long addr = ir_interp_add_buffer(machine, init, bytes);
      free(init);
      if (!addr) {
        return 0;
      }
      args[p].i = (long long)addr;
      args[p].f = 0;
      args[p].is_float = 0;
      break;
    }
    case IRV_PARAM_BUFFER: {
      long long elems = IRV_BUFFER_ELEMS[run];
      long long bytes = elems * params[p].elem_size;
      unsigned char *init = (unsigned char *)malloc((size_t)bytes);
      if (!init) {
        return 0;
      }
      unsigned int seed = 0x9E3779B9u ^ (unsigned int)(p * 2654435761u) ^
                          (unsigned int)(run * 40503u);
      if (params[p].elem_float) {
        for (long long e = 0; e < elems; e++) {
          double v = (double)(int)(irv_lcg_next(&seed) % 61) - 30.0 +
                     (double)(irv_lcg_next(&seed) % 4) * 0.25;
          if (params[p].elem_size == 4) {
            float f = (float)v;
            memcpy(init + e * 4, &f, 4);
          } else {
            memcpy(init + e * 8, &v, 8);
          }
        }
      } else {
        for (long long b = 0; b < bytes; b++) {
          init[b] = (unsigned char)(irv_lcg_next(&seed) >> 13);
        }
      }
      unsigned long long addr = ir_interp_add_buffer(machine, init, bytes);
      free(init);
      if (!addr) {
        return 0;
      }
      args[p].i = (long long)addr;
      args[p].f = 0;
      args[p].is_float = 0;
      break;
    }
    default:
      return 0;
    }
  }
  return 1;
}

static int irv_float_close(double a, double b) {
  if (g_rewrite_exact) {
    if (isnan(a) || isnan(b)) {
      return isnan(a) && isnan(b);
    }
    return a == b && signbit(a) == signbit(b);
  }
  if (a == b) {
    return 1;
  }
  if (isnan(a) && isnan(b)) {
    return 1;
  }
  double mag = fabs(a) > fabs(b) ? fabs(a) : fabs(b);
  return fabs(a - b) <= 1e-9 + 1e-6 * mag;
}

typedef struct {
  const char *pass;
  int elem_bytes;
} IRVInexactPass;

static const IRVInexactPass g_inexact_passes[] = {
    {"simd_exp_f32", 4},
    {"simd_silu_f32", 4},
};

static int irv_pass_elem_bytes(const char *pass_name) {
  if (!pass_name) {
    return 0;
  }
  for (size_t i = 0; i < sizeof(g_inexact_passes) / sizeof(*g_inexact_passes);
       i++) {
    if (strcmp(g_inexact_passes[i].pass, pass_name) == 0) {
      return g_inexact_passes[i].elem_bytes;
    }
  }
  return 0;
}

static int irv_buffers_close_f32(const unsigned char *a, const unsigned char *b,
                                 long long size, long long *at) {
  if (size % 4 != 0) {
    return 0;
  }
  for (long long i = 0; i < size; i += 4) {
    float x = 0.0f;
    float y = 0.0f;
    memcpy(&x, a + i, sizeof(x));
    memcpy(&y, b + i, sizeof(y));
    if (!irv_float_close((double)x, (double)y)) {
      *at = i;
      return 0;
    }
  }
  return 1;
}

static int irv_value_equal(const IRInterpValue *a, const IRInterpValue *b) {
  if (a->is_float || b->is_float) {
    double x = a->is_float ? a->f : (double)a->i;
    double y = b->is_float ? b->f : (double)b->i;
    return irv_float_close(x, y);
  }
  return a->i == b->i;
}

static void irv_format_value(const IRInterpValue *value, char *buffer,
                             size_t capacity) {
  if (value->is_float) {
    snprintf(buffer, capacity, "%g", value->f);
  } else {
    snprintf(buffer, capacity, "%lld", value->i);
  }
}

#define IRV_POINTER_DEPTH 2

static int irv_address_pointees_agree(IRInterpMachine *before,
                                      IRInterpMachine *after,
                                      unsigned long long address_a,
                                      unsigned long long address_b, int depth);

static long long irv_first_difference(IRInterpMachine *before,
                                      IRInterpMachine *after,
                                      const unsigned char *a,
                                      const unsigned char *b, long long size,
                                      int depth) {
  long long at = 0;
  while (at < size) {
    if (a[at] == b[at]) {
      at++;
      continue;
    }
    long long word = at & ~(long long)7;
    if (depth <= 0 || word + 8 > size) {
      return at;
    }
    unsigned long long pa = 0;
    unsigned long long pb = 0;
    memcpy(&pa, a + word, sizeof(pa));
    memcpy(&pb, b + word, sizeof(pb));
    if (irv_address_pointees_agree(before, after, pa, pb, depth - 1) != 1) {
      return at;
    }
    at = word + 8;
  }
  return -1;
}

static int irv_address_pointees_agree(IRInterpMachine *before,
                                      IRInterpMachine *after,
                                      unsigned long long address_a,
                                      unsigned long long address_b, int depth) {
  unsigned char *wa = malloc(IR_INTERP_EXTERN_MEM_CAP);
  unsigned char *wb = malloc(IR_INTERP_EXTERN_MEM_CAP);
  int result = 0;
  if (wa && wb) {
    long long na = ir_interp_pointee_window(before, address_a, wa,
                                            IR_INTERP_EXTERN_MEM_CAP);
    long long nb = ir_interp_pointee_window(after, address_b, wb,
                                            IR_INTERP_EXTERN_MEM_CAP);
    if (na < 0 && nb < 0) {
      result = ir_interp_value_is_address(before, address_a) &&
                       ir_interp_value_is_address(after, address_b)
                   ? 1
                   : -1;
    } else if (na >= 0 && na == nb) {
      result = irv_first_difference(before, after, wa, wb, na, depth) < 0;
    }
  }
  free(wa);
  free(wb);
  return result;
}

static int irv_pointees_agree(IRInterpMachine *before, IRInterpMachine *after,
                              const IRInterpValue *va,
                              const IRInterpValue *vb) {
  if (va->is_float || vb->is_float) {
    return -1;
  }
  return irv_address_pointees_agree(before, after, (unsigned long long)va->i,
                                    (unsigned long long)vb->i, IRV_POINTER_DEPTH);
}

static int irv_input_buffers_agree(IRInterpMachine *before,
                                   IRInterpMachine *after,
                                   size_t input_buffer_count, int elem_bytes,
                                   char *why, size_t why_capacity) {
  for (size_t i = 0; i < input_buffer_count; i++) {
    long long size_a = 0, size_b = 0;
    size_t slot_a = ir_interp_input_slot(before, i);
    size_t slot_b = ir_interp_input_slot(after, i);
    const unsigned char *a = ir_interp_buffer_data(before, slot_a, &size_a);
    const unsigned char *b = ir_interp_buffer_data(after, slot_b, &size_b);
    int freed_a = ir_interp_buffer_freed(before, slot_a);
    int freed_b = ir_interp_buffer_freed(after, slot_b);
    if (freed_a != freed_b) {
      snprintf(why, why_capacity,
               "input buffer %zu was released on %s side only", i,
               freed_a ? "the pre-pass" : "the post-pass");
      return 0;
    }
    if (freed_a) {
      continue;
    }
    if (!a || !b || size_a != size_b) {
      snprintf(why, why_capacity, "input buffer %zu shape changed", i);
      return 0;
    }
    if (memcmp(a, b, (size_t)size_a) != 0) {
      long long at = 0;
      if (elem_bytes == 4 && irv_buffers_close_f32(a, b, size_a, &at)) {
        continue;
      }
      if (elem_bytes == 4 && size_a % 4 == 0) {
        float x = 0.0f;
        float y = 0.0f;
        memcpy(&x, a + at, sizeof(x));
        memcpy(&y, b + at, sizeof(y));
        snprintf(why, why_capacity,
                 "buffer arg %zu differs at element %lld (%g -> %g)", i,
                 at / 4, (double)x, (double)y);
        return 0;
      }
      at = irv_first_difference(before, after, a, b, size_a, IRV_POINTER_DEPTH);
      if (at < 0) {
        continue;
      }
      snprintf(why, why_capacity,
               "buffer arg %zu differs at byte %lld (0x%02X -> 0x%02X)", i, at,
               a[at], b[at]);
      return 0;
    }
  }
  return 1;
}

static int irv_global_agrees(IRInterpMachine *before, IRInterpMachine *after,
                             const char *name, char *why,
                             size_t why_capacity) {
  IRInterpValue va = ir_interp_global_content(before, name);
  IRInterpValue vb = ir_interp_global_content(after, name);
  int pointees = irv_pointees_agree(before, after, &va, &vb);
  if (pointees == 0 || (pointees < 0 && !irv_value_equal(&va, &vb))) {
    char a[48], b[48];
    irv_format_value(&va, a, sizeof(a));
    irv_format_value(&vb, b, sizeof(b));
    snprintf(why, why_capacity, "global '%s' was %s, is now %s%s", name, a, b,
             pointees == 0 ? " (different memory)" : "");
    return 0;
  }
  return 1;
}

static int irv_compare_observations(IRInterpMachine *before,
                                    IRInterpMachine *after,
                                    const IRInterpValue *ret_before,
                                    const IRInterpValue *ret_after,
                                    size_t input_buffer_count, int elem_bytes,
                                    char *why, size_t why_capacity) {
  {
    int pointees = irv_pointees_agree(before, after, ret_before, ret_after);
    if (pointees == 0 ||
        (pointees < 0 && !irv_value_equal(ret_before, ret_after))) {
      char a[48], b[48];
      irv_format_value(ret_before, a, sizeof(a));
      irv_format_value(ret_after, b, sizeof(b));
      snprintf(why, why_capacity, "return value was %s, is now %s%s", a, b,
               pointees == 0 ? " (different memory)" : "");
      return 0;
    }
  }

  if (!irv_input_buffers_agree(before, after, input_buffer_count, elem_bytes,
                               why, why_capacity)) {
    return 0;
  }

  size_t trace_a = ir_interp_extern_trace_count(before);
  size_t trace_b = ir_interp_extern_trace_count(after);
  if (trace_a != trace_b) {
    size_t common = trace_a < trace_b ? trace_a : trace_b;
    size_t at = 0;
    while (at < common &&
           strcmp(ir_interp_extern_trace(before, at)->name,
                  ir_interp_extern_trace(after, at)->name) == 0) {
      at++;
    }
    const IRInterpExternCall *odd =
        trace_a > trace_b ? ir_interp_extern_trace(before, at)
                          : ir_interp_extern_trace(after, at);
    snprintf(why, why_capacity,
             "extern call count was %zu, is now %zu (%s call #%zu: '%s')",
             trace_a, trace_b, trace_a > trace_b ? "removed" : "added", at,
             odd ? odd->name : "?");
    return 0;
  }
  for (size_t i = 0; i < trace_a; i++) {
    const IRInterpExternCall *a = ir_interp_extern_trace(before, i);
    const IRInterpExternCall *b = ir_interp_extern_trace(after, i);
    if (strcmp(a->name, b->name) != 0) {
      snprintf(why, why_capacity, "extern call %zu was %s, is now %s", i,
               a->name, b->name);
      return 0;
    }
    if (a->arg_count != b->arg_count) {
      snprintf(why, why_capacity, "extern call %zu (%s) arity changed", i,
               a->name);
      return 0;
    }
    for (size_t j = 0; j < a->arg_count; j++) {
      if (!a->arg_is_pointer[j] && !b->arg_is_pointer[j] &&
          !irv_value_equal(&a->args[j], &b->args[j])) {
        snprintf(why, why_capacity, "extern call %zu (%s) argument %zu differs",
                 i, a->name, j);
        return 0;
      }
      if (a->arg_is_pointer[j] != b->arg_is_pointer[j]) {
        snprintf(why, why_capacity,
                 "extern call %zu (%s) argument %zu %s a pointer", i, a->name,
                 j, a->arg_is_pointer[j] ? "stopped being" : "became");
        return 0;
      }
      if (a->arg_mem_len[j] != b->arg_mem_len[j]) {
        snprintf(why, why_capacity,
                 "extern call %zu (%s) argument %zu addresses %u bytes, now %u",
                 i, a->name, j, (unsigned)a->arg_mem_len[j],
                 (unsigned)b->arg_mem_len[j]);
        return 0;
      }
      if (a->arg_mem_len[j] > 0 &&
          memcmp(a->arg_mem[j], b->arg_mem[j], a->arg_mem_len[j]) != 0) {
        unsigned at = 0;
        while (at < a->arg_mem_len[j] && a->arg_mem[j][at] == b->arg_mem[j][at]) {
          at++;
        }
        snprintf(why, why_capacity,
                 "extern call %zu (%s) argument %zu points to differing bytes "
                 "at offset %u of %u (0x%02X -> 0x%02X)",
                 i, a->name, j, at, (unsigned)a->arg_mem_len[j],
                 a->arg_mem[j][at], b->arg_mem[j][at]);
        return 0;
      }
    }
  }

  size_t cap_a = ir_interp_global_count(before);
  size_t cap_b = ir_interp_global_count(after);
  const char **names = malloc((cap_a + cap_b + 1) * sizeof(*names));
  size_t count = 0;
  int agree = 1;
  if (!names) {
    snprintf(why, why_capacity, "out of memory comparing globals");
    return 0;
  }
  for (size_t i = 0; i < cap_a; i++) {
    const char *name = ir_interp_global_name(before, i);
    if (name) {
      names[count++] = name;
    }
  }
  for (size_t i = 0; i < cap_b; i++) {
    const char *name = ir_interp_global_name(after, i);
    if (name) {
      names[count++] = name;
    }
  }
  for (size_t i = 0; i < count && agree; i++) {
    agree = irv_global_agrees(before, after, names[i], why, why_capacity);
  }
  free(names);
  return agree;
}

void ir_verify_maybe_sabotage(IRFunction *function, const char *pass_name,
                              int *changed) {
  if (!g_active || g_sabotage_fired || !function || !pass_name) {
    return;
  }
  const char *spec = getenv("METTLE_VERIFY_BREAK");
  if (!spec || !spec[0]) {
    return;
  }
  char pass_part[96];
  const char *colon = strchr(spec, ':');
  if (colon) {
    size_t n = (size_t)(colon - spec);
    if (n >= sizeof(pass_part)) {
      return;
    }
    memcpy(pass_part, spec, n);
    pass_part[n] = '\0';
    if (!function->name || strcmp(colon + 1, function->name) != 0) {
      return;
    }
  } else {
    snprintf(pass_part, sizeof(pass_part), "%s", spec);
  }
  if (strcmp(pass_part, pass_name) != 0) {
    return;
  }
  for (size_t i = 0; i < function->instruction_count; i++) {
    IRInstruction *insn = &function->instructions[i];
    if (insn->op == IR_OP_BINARY && insn->text && !insn->is_float &&
        (strcmp(insn->text, "+") == 0 || strcmp(insn->text, "-") == 0 ||
         strcmp(insn->text, "*") == 0) &&
        insn->rhs.kind == IR_OPERAND_INT) {
      insn->rhs.int_value += 1;
      g_sabotage_fired = 1;
      g_sabotage_pending = 1;
      if (changed) {
        *changed = 1;
      }
      return;
    }
  }
}

typedef enum {
  IRV_RUN_OK,
  IRV_RUN_GUARD_TRAP,
  IRV_RUN_TRAP,
  IRV_RUN_RESOURCE,
  IRV_RUN_UNVERIFIABLE
} IRVRunOutcome;

static IRVRunOutcome irv_run_one(IRInterpMachine *machine, IRFunction *fn,
                                 const IRInterpValue *args, size_t arg_count,
                                 IRInterpValue *ret, char *detail,
                                 size_t detail_capacity) {
  IRInterpStatus status =
      ir_interp_run(machine, fn, args, arg_count, ret, IRV_FUEL_PER_RUN);
  switch (status) {
  case IR_INTERP_OK:
    return IRV_RUN_OK;
  case IR_INTERP_GUARD_TRAP:
    snprintf(detail, detail_capacity, "%s", ir_interp_status_detail(machine));
    return IRV_RUN_GUARD_TRAP;
  case IR_INTERP_UNSUPPORTED:
    snprintf(detail, detail_capacity, "%s", ir_interp_status_detail(machine));
    return IRV_RUN_UNVERIFIABLE;
  case IR_INTERP_FUEL:
  case IR_INTERP_DEPTH:
    snprintf(detail, detail_capacity, "%s", ir_interp_status_detail(machine));
    return IRV_RUN_RESOURCE;
  default:
    snprintf(detail, detail_capacity, "%s", ir_interp_status_detail(machine));
    return IRV_RUN_TRAP;
  }
}

static void irv_format_call(const IRFunction *function,
                            const IRVParamInfo *params,
                            const IRInterpValue *args, size_t arg_count,
                            int run, char *out, size_t capacity) {
  size_t off = (size_t)snprintf(out, capacity, "%s(",
                                function->name ? function->name : "?");
  for (size_t i = 0; i < arg_count && off + 1 < capacity; i++) {
    char value[48];
    if (params[i].kind == IRV_PARAM_BUFFER) {
      snprintf(value, sizeof(value), "<buf:%lld elems>",
               IRV_BUFFER_ELEMS[run]);
    } else if (params[i].kind == IRV_PARAM_CSTRING) {
      snprintf(value, sizeof(value), "<cstring>");
    } else if (params[i].kind == IRV_PARAM_STRING) {
      snprintf(value, sizeof(value), "<string:%lld>",
               7 + (long long)run * 3 + (long long)i);
    } else if (params[i].kind == IRV_PARAM_FUNCTION) {
      snprintf(value, sizeof(value), "<%s>",
               params[i].type_name ? params[i].type_name : "fn");
    } else if (params[i].kind == IRV_PARAM_AGGREGATE) {
      snprintf(value, sizeof(value), "<%d-byte value>", params[i].elem_size);
    } else {
      irv_format_value(&args[i], value, sizeof(value));
    }
    off += (size_t)snprintf(out + off, capacity - off, "%s%s",
                            i == 0 ? "" : ", ", value);
    if (off >= capacity) {
      return;
    }
  }
  if (off + 1 < capacity) {
    snprintf(out + off, capacity - off, ")");
  }
}

typedef enum {
  IRV_CHECK_VALIDATED,
  IRV_CHECK_DIVERGED,
  IRV_CHECK_UNVERIFIABLE,
  IRV_CHECK_NO_INPUT
} IRVCheckOutcome;

typedef struct {
  char why[192];
  char cex[288];
  char skip_reason[160];
  int run;
} IRVCheckResult;

#define IRV_MAX_HARVESTED 6
#define IRV_MAX_HARVEST_VALUES 48

typedef struct {
  long long values[IRV_MAX_HARVEST_VALUES];
  int count;
  int probe_start;
  int cross_base;
  int cross_count;
} IRVHarvest;

#define IRV_CROSS_MAX_INT_PARAMS 3

static int irv_harvest_extra_runs(const IRVHarvest *harvest) {
  return harvest ? harvest->count + harvest->cross_count : 0;
}

static void irv_harvest_plan_cross(IRVHarvest *harvest,
                                   const IRVParamInfo *params,
                                   size_t param_count) {
  int n = harvest->count - harvest->probe_start;
  int int_params = 0;
  harvest->cross_count = 0;
  for (size_t p = 0; p < param_count; p++) {
    if (params[p].kind == IRV_PARAM_INT) {
      int_params++;
    }
  }
  if (n <= 0 || harvest->cross_base <= 0 || int_params < 2 ||
      int_params > IRV_CROSS_MAX_INT_PARAMS) {
    return;
  }
  int base = harvest->cross_base < n ? harvest->cross_base : n;
  int total = 1;
  for (int i = 0; i < int_params; i++) {
    total *= base;
  }
  harvest->cross_base = base;
  harvest->cross_count = total;
}

static void irv_harvest_run_values(const IRVHarvest *harvest, int extra_run,
                                   const IRVParamInfo *params,
                                   size_t param_count, long long *out,
                                   int *probe_ordinal) {
  int n = harvest->count - harvest->probe_start;
  *probe_ordinal = -1;
  if (extra_run < harvest->probe_start || n <= 0) {
    for (size_t p = 0; p < param_count; p++) {
      out[p] = harvest->values[extra_run];
    }
    return;
  }
  int k = extra_run - harvest->probe_start;
  if (k < n) {
    *probe_ordinal = k;
    for (size_t p = 0; p < param_count; p++) {
      out[p] = harvest->values[harvest->probe_start + (k + (int)p) % n];
    }
    return;
  }
  k -= n;
  *probe_ordinal = k;
  int base = harvest->cross_base;
  int digit = 0;
  for (size_t p = 0; p < param_count; p++) {
    if (params[p].kind != IRV_PARAM_INT) {
      out[p] = 0;
      continue;
    }
    int stride = 1;
    for (int d = 0; d < digit; d++) {
      stride *= base;
    }
    out[p] = harvest->values[harvest->probe_start + (k / stride) % base];
    digit++;
  }
}

static void irv_harvest_push(IRVHarvest *h, long long v) {
  if (h->count >= (int)(sizeof(h->values) / sizeof(h->values[0]))) {
    return;
  }
  for (int i = 0; i < h->count; i++) {
    if (h->values[i] == v) {
      return;
    }
  }
  h->values[h->count++] = v;
}

static void irv_harvest_stream(const IRInstruction *instructions, size_t count,
                               IRVHarvest *h, int *distinct) {
  for (size_t i = 0; i < count && *distinct < IRV_MAX_HARVESTED; i++) {
    const IRInstruction *in = &instructions[i];
    if (in->op != IR_OP_BINARY && in->op != IR_OP_BRANCH_ZERO &&
        in->op != IR_OP_BRANCH_EQ) {
      continue;
    }
    const IROperand *sides[2] = {&in->lhs, &in->rhs};
    for (int s = 0; s < 2; s++) {
      if (sides[s]->kind != IR_OPERAND_INT) {
        continue;
      }
      long long c = sides[s]->int_value;
      if (c == 0 || c == 1) {
        continue;
      }
      int before = h->count;
      irv_harvest_push(h, c);
      irv_harvest_push(h, c + 1);
      if (h->count != before) {
        (*distinct)++;
      }
    }
  }
}

static IRVCheckOutcome irv_check_function_ex(IRProgram *program,
                                             IRFunction *function,
                                             const IRVerifySnapshot *snapshot,
                                             IRVCheckResult *result,
                                             const IRVHarvest *harvest,
                                             int elem_bytes,
                                             IRFunction *guard,
                                             int *guard_hits);

static IRVCheckOutcome irv_check_function(IRProgram *program,
                                          IRFunction *function,
                                          const IRVerifySnapshot *snapshot,
                                          IRVCheckResult *result,
                                          int elem_bytes) {
  return irv_check_function_ex(program, function, snapshot, result, NULL,
                               elem_bytes, NULL, NULL);
}

static int irv_guard_admits(IRProgram *program, IRFunction *guard,
                            const IRVParamInfo *params, size_t param_count,
                            int shape_run, const long long *boundary,
                            int probe_ordinal) {
  IRInterpMachine *machine = ir_interp_create(program);
  IRInterpValue args[IRV_MAX_PARAMS] = {{0}};
  IRInterpValue verdict = {0, 0, 0, 0, 0};
  int admits = 0;
  if (!machine) {
    return 0;
  }
  ir_interp_set_heap_limit(machine, IRV_HEAP_LIMIT);
  ir_interp_deny_host(machine);
  if (irv_setup_machine(machine, guard, program, params, param_count,
                        shape_run, args, boundary, probe_ordinal) &&
      ir_interp_run(machine, guard, args, param_count, &verdict,
                    IRV_FUEL_PER_RUN) == IR_INTERP_OK &&
      !verdict.undefined) {
    admits = verdict.is_float ? (verdict.f != 0.0) : (verdict.i != 0);
  }
  ir_interp_destroy(machine);
  return admits;
}

static int irv_runs_left(int runs, int run, size_t param_count,
                         const IRFunction *guard,
                         const IRInterpMachine *before,
                         const IRInterpMachine *after) {
  int repeats = param_count == 0 && !guard && !ir_interp_touched_host(before) &&
                !ir_interp_touched_host(after);
  return repeats ? run + 1 : runs;
}

static IRVCheckOutcome irv_check_function_ex(IRProgram *program,
                                          IRFunction *function,
                                          const IRVerifySnapshot *snapshot,
                                          IRVCheckResult *result,
                                          const IRVHarvest *harvest,
                                          int elem_bytes,
                                          IRFunction *guard,
                                          int *guard_hits) {
  result->why[0] = '\0';
  result->cex[0] = '\0';
  result->skip_reason[0] = '\0';
  result->run = -1;
  if (guard_hits) {
    *guard_hits = 0;
  }

  size_t param_count = function->parameter_count;
  IRVParamInfo params[IRV_MAX_PARAMS];
  if (param_count > IRV_MAX_PARAMS) {
    snprintf(result->skip_reason, sizeof(result->skip_reason),
             "more than 12 parameters");
    return IRV_CHECK_UNVERIFIABLE;
  }
  for (size_t i = 0; i < param_count; i++) {
    params[i] = irv_classify_param(program, function->parameter_types
                                                ? function->parameter_types[i]
                                                : NULL);
    if (params[i].kind == IRV_PARAM_UNSUPPORTED) {
      snprintf(result->skip_reason, sizeof(result->skip_reason),
               "parameter type '%s'",
               function->parameter_types && function->parameter_types[i]
                   ? function->parameter_types[i]
                   : "?");
      return IRV_CHECK_UNVERIFIABLE;
    }
  }

  IRFunction before_fn;
  memset(&before_fn, 0, sizeof(before_fn));
  before_fn.name = function->name;
  before_fn.parameter_names = function->parameter_names;
  before_fn.parameter_types = function->parameter_types;
  before_fn.parameter_count = function->parameter_count;
  before_fn.return_type_name = function->return_type_name;
  before_fn.instructions = snapshot->instructions;
  before_fn.instruction_count = snapshot->instruction_count;

  int usable_inputs = 0;
  int stats = irv_stats_enabled();
  const int harvested = irv_harvest_extra_runs(harvest);
  char last_unusable[128] = "";
  int runs = IRV_INPUT_RUNS + harvested;
  for (int run = 0; run < runs; run++) {
    double t0 = stats ? irv_now_ms() : 0.0;
    IRInterpMachine *machine_before = ir_interp_create(program);
    IRInterpMachine *machine_after = ir_interp_create(program);
    if (!machine_before || !machine_after) {
      ir_interp_destroy(machine_before);
      ir_interp_destroy(machine_after);
      break;
    }
    ir_interp_deny_host(machine_before);
    ir_interp_deny_host(machine_after);
    ir_interp_set_heap_limit(machine_before, IRV_HEAP_LIMIT);
    ir_interp_set_heap_limit(machine_after, IRV_HEAP_LIMIT);
    ir_interp_set_override(machine_before, function->name, &before_fn);
    ir_interp_detect_cycles(machine_before, 1);
    ir_interp_detect_cycles(machine_after, 1);

    IRInterpValue args_before[IRV_MAX_PARAMS] = {{0}};
    IRInterpValue args_after[IRV_MAX_PARAMS] = {{0}};
    long long boundary_values[IRV_MAX_PARAMS];
    const long long *boundary = NULL;
    int probe_ordinal = -1;
    if (run >= IRV_INPUT_RUNS) {
      irv_harvest_run_values(harvest, run - IRV_INPUT_RUNS, params,
                             param_count, boundary_values, &probe_ordinal);
      boundary = boundary_values;
    }
    const int shape_run = (run >= IRV_INPUT_RUNS) ? 0 : run;
    if (guard) {
      if (!irv_guard_admits(program, guard, params, param_count, shape_run,
                            boundary, probe_ordinal)) {
        ir_interp_destroy(machine_before);
        ir_interp_destroy(machine_after);
        continue;
      }
      if (guard_hits) {
        (*guard_hits)++;
      }
    }
    if (!irv_setup_machine(machine_before, function, program, params,
                           param_count, shape_run, args_before, boundary,
                           probe_ordinal) ||
        !irv_setup_machine(machine_after, function, program, params,
                           param_count, shape_run, args_after, boundary,
                           probe_ordinal)) {
      ir_interp_destroy(machine_before);
      ir_interp_destroy(machine_after);
      continue;
    }
    size_t input_buffer_count = ir_interp_input_count(machine_before);

    IRInterpValue ret_before = {0}, ret_after = {0};
    char detail_before[128] = "", detail_after[128] = "";
    double t1 = stats ? irv_now_ms() : 0.0;
    IRVRunOutcome outcome_before =
        irv_run_one(machine_before, &before_fn, args_before, param_count,
                    &ret_before, detail_before, sizeof(detail_before));
    double t2 = stats ? irv_now_ms() : 0.0;
    IRVRunOutcome outcome_after =
        irv_run_one(machine_after, function, args_after, param_count,
                    &ret_after, detail_after, sizeof(detail_after));
    runs = irv_runs_left(runs, run, param_count, guard, machine_before,
                         machine_after);
    if (stats) {
      double t3 = irv_now_ms();
      g_ms_setup += t1 - t0;
      g_ms_before += t2 - t1;
      g_ms_after += t3 - t2;
      g_n_before++;
      g_n_after++;
    }

    if (outcome_before == IRV_RUN_UNVERIFIABLE ||
        outcome_after == IRV_RUN_UNVERIFIABLE) {
      snprintf(result->skip_reason, sizeof(result->skip_reason),
               "unsupported construct: %s",
               outcome_after == IRV_RUN_UNVERIFIABLE ? detail_after
                                                     : detail_before);
      ir_interp_destroy(machine_before);
      ir_interp_destroy(machine_after);
      return IRV_CHECK_UNVERIFIABLE;
    }

    if (outcome_before == IRV_RUN_GUARD_TRAP &&
        outcome_after == IRV_RUN_GUARD_TRAP) {
      usable_inputs++;
      ir_interp_destroy(machine_before);
      ir_interp_destroy(machine_after);
      continue;
    }
    if ((outcome_before == IRV_RUN_GUARD_TRAP && outcome_after == IRV_RUN_OK) ||
        (outcome_before == IRV_RUN_OK && outcome_after == IRV_RUN_GUARD_TRAP)) {
      snprintf(result->why, sizeof(result->why), "%s (%s)",
               outcome_after == IRV_RUN_GUARD_TRAP
                   ? "pass made a completing program hit a runtime guard trap"
                   : "pass removed a runtime guard trap the program hit",
               outcome_after == IRV_RUN_GUARD_TRAP ? detail_after
                                                   : detail_before);
      goto divergence;
    }

    if (outcome_before != IRV_RUN_OK || outcome_after != IRV_RUN_OK) {
      int trap_before = outcome_before == IRV_RUN_TRAP &&
                        strstr(detail_before, "out of bounds") == NULL;
      int trap_after = outcome_after == IRV_RUN_TRAP &&
                       strstr(detail_after, "out of bounds") == NULL;
      if (trap_before != trap_after &&
          (outcome_before == IRV_RUN_OK || outcome_after == IRV_RUN_OK)) {
        snprintf(result->why, sizeof(result->why), "%s: %s",
                 trap_after ? "pass introduced a trap"
                            : "pass removed a trap",
                 trap_after ? detail_after : detail_before);
        goto divergence;
      }
      snprintf(last_unusable, sizeof(last_unusable), "%s",
               outcome_before != IRV_RUN_OK ? detail_before : detail_after);
      ir_interp_destroy(machine_before);
      ir_interp_destroy(machine_after);
      continue;
    }

    if (ret_before.undefined || ret_after.undefined) {
      snprintf(last_unusable, sizeof(last_unusable),
               "read something nothing had written");
      ir_interp_destroy(machine_before);
      ir_interp_destroy(machine_after);
      continue;
    }

    if (!irv_compare_observations(machine_before, machine_after, &ret_before,
                                  &ret_after, input_buffer_count, elem_bytes,
                                  result->why, sizeof(result->why))) {
      goto divergence;
    }

    usable_inputs++;
    ir_interp_destroy(machine_before);
    ir_interp_destroy(machine_after);
    continue;

  divergence:
    result->run = run;
    irv_format_call(function, params, args_before, param_count, run,
                    result->cex, sizeof(result->cex));
    ir_interp_destroy(machine_before);
    ir_interp_destroy(machine_after);
    return IRV_CHECK_DIVERGED;
  }

  if (usable_inputs == 0) {
    if (guard && guard_hits && *guard_hits == 0) {
      snprintf(result->skip_reason, sizeof(result->skip_reason),
               "no generated input satisfied the guard");
      return IRV_CHECK_NO_INPUT;
    }
    if (last_unusable[0]) {
      snprintf(result->skip_reason, sizeof(result->skip_reason),
               "no executable inputs (%s)", last_unusable);
    } else {
      snprintf(result->skip_reason, sizeof(result->skip_reason),
               "no executable inputs (traps/fuel on all sets)");
    }
    return IRV_CHECK_NO_INPUT;
  }
  return IRV_CHECK_VALIDATED;
}

static void irv_report_divergence(IRFunction *function, const char *pass_name,
                                  const IRVCheckResult *result) {
  const char *red = irv_color() ? "\x1b[31m\x1b[1m" : "";
  const char *cyan = irv_color() ? "\x1b[36m" : "";
  const char *reset = irv_color() ? "\x1b[0m" : "";

  fprintf(stderr,
          "\n%sverify: MISCOMPILE CAUGHT%s: pass '%s' changed the observable "
          "behavior of function '%s'\n",
          red, reset, pass_name, function->name ? function->name : "?");
  fprintf(stderr, "  %scounterexample%s (input set %d): %s\n", cyan, reset,
          result->run, result->cex);
  fprintf(stderr, "  %sdivergence%s: %s\n", cyan, reset, result->why);
  if (g_default_mode) {
    fprintf(stderr,
            "  %saction%s: the IR from before the stage restored; the stage "
            "runs again with every pass checked\n",
            cyan, reset);
    return;
  }
  fprintf(stderr,
          "  %saction%s: pre-pass IR restored; '%s' quarantined for '%s'; "
          "compilation continues from validated IR\n",
          cyan, reset, pass_name, function->name ? function->name : "?");
}

#define IRV_DEFAULT_CONFLICTS 2000u
#define IRV_DEFAULT_PROPAGATIONS 4000000u
#define IRV_FULL_CONFLICTS 10000u

static void irv_check_smt(IRFunction *function,
                          const IRVerifySnapshot *snapshot,
                          IRSmtReport *smt) {
  ir_smt_set_effort(g_default_mode ? IRV_DEFAULT_CONFLICTS : IRV_FULL_CONFLICTS,
                    g_default_mode ? IRV_DEFAULT_PROPAGATIONS : 0u,
                    g_default_mode ? 2 : 1, g_default_mode);
  ir_smt_check_equivalence(g_program, function, snapshot->instructions,
                           snapshot->instruction_count, function,
                           function->instructions,
                           function->instruction_count, NULL, smt);
  ir_smt_set_effort(IRV_FULL_CONFLICTS, 0u, 0, 0);
}

static IRVCheckOutcome irv_confirm_refutation(IRFunction *function,
                                              IRVerifySnapshot *snapshot,
                                              const IRSmtReport *smt,
                                              const char *pass_name,
                                              IRVCheckResult *result) {
  IRVHarvest harvest;
  memset(&harvest, 0, sizeof(harvest));
  int distinct = 0;
  irv_harvest_stream(function->instructions, function->instruction_count,
                     &harvest, &distinct);
  irv_harvest_stream(snapshot->instructions, snapshot->instruction_count,
                     &harvest, &distinct);
  harvest.probe_start = harvest.count;
  for (size_t i = 0; i < smt->input_count; i++) {
    if (harvest.count < IRV_MAX_HARVEST_VALUES) {
      harvest.values[harvest.count++] = smt->inputs[i];
    }
  }
  if (function->parameter_count <= IRV_MAX_PARAMS) {
    IRVParamInfo params[IRV_MAX_PARAMS];
    for (size_t i = 0; i < function->parameter_count; i++) {
      params[i] = irv_classify_param(
          g_program,
          function->parameter_types ? function->parameter_types[i] : NULL);
    }
    harvest.cross_base = 12;
    irv_harvest_plan_cross(&harvest, params, function->parameter_count);
  }
  return irv_check_function_ex(g_program, function, snapshot, result, &harvest,
                               irv_pass_elem_bytes(pass_name), NULL, NULL);
}

int ir_verify_check_pass(IRFunction *function, IRVerifySnapshot *snapshot,
                         const char *pass_name, int *changed) {
  if (!g_active || !function || !snapshot || !pass_name) {
    return 1;
  }
  if (!changed || !*changed) {
    return 1;
  }

  g_apps_checked++;

  IRVCheckResult result;
  IRVCheckOutcome outcome;
  IRSmtReport smt;
  irv_check_smt(function, snapshot, &smt);
  int sabotaged = g_sabotage_pending;
  g_sabotage_pending = 0;
  if (smt.verdict == IR_SMT_PROVED) {
    if (sabotaged) {
      fprintf(stderr,
              "verify: the SMT solver proved the application that "
              "METTLE_VERIFY_BREAK altered in '%s' after '%s'\n",
              function->name ? function->name : "?", pass_name);
    }
    g_apps_validated++;
    g_apps_proved++;
    return 1;
  }
  if (smt.verdict == IR_SMT_UNKNOWN && irv_stats_enabled()) {
    irv_note_smt_reason(smt.why);
  }
  if (smt.verdict == IR_SMT_UNKNOWN && g_default_mode) {
    return 1;
  }
  if (smt.verdict == IR_SMT_REFUTED) {
    outcome = irv_confirm_refutation(function, snapshot, &smt, pass_name,
                                     &result);
    if (outcome != IRV_CHECK_DIVERGED) {
      g_apps_smt_unconfirmed++;
      if (irv_stats_enabled()) {
        fprintf(stderr, "  smt refuted %s in %s, not reproduced\n", pass_name,
                function->name ? function->name : "?");
      }
      if (g_default_mode) {
        return 1;
      }
      outcome = irv_check_function(g_program, function, snapshot, &result,
                                   irv_pass_elem_bytes(pass_name));
    }
  } else {
    outcome = irv_check_function(g_program, function, snapshot, &result,
                                 irv_pass_elem_bytes(pass_name));
  }
  switch (outcome) {
  case IRV_CHECK_UNVERIFIABLE:
    irv_note_skip(function, result.skip_reason);
    g_apps_unverifiable++;
    return 1;
  case IRV_CHECK_NO_INPUT:
    irv_note_skip(function, result.skip_reason);
    g_apps_no_input++;
    return 1;
  case IRV_CHECK_DIVERGED:
    irv_report_divergence(function, pass_name, &result);
    g_divergences++;
    irv_quarantine_add(function, pass_name);
    if (irv_restore(function, snapshot)) {
      *changed = 0;
    }
    return 0;
  case IRV_CHECK_VALIDATED:
  default:
    g_apps_validated++;
    return 1;
  }
}

IRVerifyRewriteVerdict ir_verify_check_rewrite(
    IRProgram *program, IRFunction *function, const IRVerifySnapshot *snapshot,
    char *why, size_t why_capacity, char *counterexample, size_t cex_capacity,
    char *skip_reason, size_t skip_capacity) {
  return ir_verify_check_rewrite_guarded(
      program, function, snapshot, NULL, NULL, why, why_capacity,
      counterexample, cex_capacity, skip_reason, skip_capacity);
}

IRVerifyRewriteVerdict ir_verify_check_rewrite_guarded(
    IRProgram *program, IRFunction *function, const IRVerifySnapshot *snapshot,
    IRFunction *guard, int *guard_hits, char *why, size_t why_capacity,
    char *counterexample, size_t cex_capacity, char *skip_reason,
    size_t skip_capacity) {
  return ir_verify_check_rewrite_probed(
      program, function, snapshot, guard, guard_hits, NULL, 0, why,
      why_capacity, counterexample, cex_capacity, skip_reason, skip_capacity);
}

static IRVerifyRewriteVerdict irv_check_rewrite_probed(
    IRProgram *program,
    IRFunction *function,
    const IRVerifySnapshot *snapshot,
    IRFunction *guard,
    int *guard_hits,
    const long long *probes,
    int probe_count,
    char *why,
    size_t why_capacity,
    char *counterexample,
    size_t cex_capacity,
    char *skip_reason,
    size_t skip_capacity
);

static int irv_calls_in(const IRInstruction *instructions, size_t count) {
  for (size_t index = 0; index < count; index++) {
    IROpcode opcode = instructions[index].op;
    if (opcode == IR_OP_CALL || opcode == IR_OP_CALL_INDIRECT || opcode == IR_OP_GPU_LAUNCH) {
      return 1;
    }
  }

  return 0;
}

static int irv_calls_out(const IRFunction *function, const IRVerifySnapshot *snapshot) {
  if (!function || !snapshot) {
    return 1;
  }

  return irv_calls_in(function->instructions, function->instruction_count) ||
         irv_calls_in(snapshot->instructions, snapshot->instruction_count);
}

IRVerifyRewriteVerdict ir_verify_check_rewrite_probed(
    IRProgram *program, IRFunction *function, const IRVerifySnapshot *snapshot,
    IRFunction *guard, int *guard_hits, const long long *probes,
    int probe_count, char *why, size_t why_capacity, char *counterexample,
    size_t cex_capacity, char *skip_reason, size_t skip_capacity) {
  IRVerifyRewriteVerdict verdict;
  int alone = guard != NULL || irv_calls_out(function, snapshot);
  if (alone) {
    mettle_function_jobs_exclusive_begin();
  }

  verdict = irv_check_rewrite_probed(
      program,
      function,
      snapshot,
      guard,
      guard_hits,
      probes,
      probe_count,
      why,
      why_capacity,
      counterexample,
      cex_capacity,
      skip_reason,
      skip_capacity
  );
  if (alone) {
    mettle_function_jobs_exclusive_end();
  }

  return verdict;
}

static IRVerifyRewriteVerdict irv_check_rewrite_probed(
    IRProgram *program,
    IRFunction *function,
    const IRVerifySnapshot *snapshot,
    IRFunction *guard,
    int *guard_hits,
    const long long *probes,
    int probe_count,
    char *why,
    size_t why_capacity,
    char *counterexample,
    size_t cex_capacity,
    char *skip_reason,
    size_t skip_capacity
) {
  if (guard_hits) {
    *guard_hits = 0;
  }
  if (why && why_capacity) {
    why[0] = '\0';
  }
  if (counterexample && cex_capacity) {
    counterexample[0] = '\0';
  }
  if (skip_reason && skip_capacity) {
    skip_reason[0] = '\0';
  }
  if (!program || !function || !snapshot) {
    if (skip_reason && skip_capacity) {
      snprintf(skip_reason, skip_capacity, "nothing to check");
    }
    return IR_VERIFY_REWRITE_UNVERIFIABLE;
  }

  IRVHarvest harvest;
  memset(&harvest, 0, sizeof(harvest));
  int distinct = 0;
  irv_harvest_stream(function->instructions, function->instruction_count,
                     &harvest, &distinct);
  irv_harvest_stream(snapshot->instructions, snapshot->instruction_count,
                     &harvest, &distinct);
  harvest.probe_start = harvest.count;
  for (int i = 0; i < probe_count && probes; i++) {
    if (harvest.count < IRV_MAX_HARVEST_VALUES) {
      harvest.values[harvest.count++] = probes[i];
    }
  }
  if (probe_count > 0 && function->parameter_count <= IRV_MAX_PARAMS) {
    IRVParamInfo params[IRV_MAX_PARAMS];
    for (size_t i = 0; i < function->parameter_count; i++) {
      params[i] = irv_classify_param(program, function->parameter_types
                                                  ? function->parameter_types[i]
                                                  : NULL);
    }
    harvest.cross_base = 12;
    irv_harvest_plan_cross(&harvest, params, function->parameter_count);
  }
  g_last_input_runs = IRV_INPUT_RUNS + irv_harvest_extra_runs(&harvest);

  IRVCheckResult result;
  switch (irv_check_function_ex(program, function, snapshot, &result, &harvest,
                                0, guard, guard_hits)) {
  case IRV_CHECK_DIVERGED:
    if (why && why_capacity) {
      snprintf(why, why_capacity, "%s", result.why);
    }
    if (counterexample && cex_capacity) {
      snprintf(counterexample, cex_capacity, "(input set %d) %s", result.run,
               result.cex);
    }
    return IR_VERIFY_REWRITE_DIVERGED;
  case IRV_CHECK_UNVERIFIABLE:
  case IRV_CHECK_NO_INPUT:
    if (skip_reason && skip_capacity) {
      snprintf(skip_reason, skip_capacity, "%s", result.skip_reason);
    }
    return IR_VERIFY_REWRITE_UNVERIFIABLE;
  case IRV_CHECK_VALIDATED:
  default:
    return IR_VERIFY_REWRITE_VALIDATED;
  }
}

IRVerifySnapshot *ir_verify_stage_begin(IRFunction *function) {
  if (!g_active || !g_default_mode || g_in_stage) {
    return NULL;
  }
  IRVerifySnapshot *snap = ir_verify_snapshot_capture(function);
  g_in_stage = snap != NULL;
  return snap;
}

int ir_verify_stage_end(IRFunction *function, IRVerifySnapshot *snapshot,
                        const char *stage, int (*run)(IRFunction *function)) {
  if (!snapshot) {
    return 1;
  }
  g_in_stage = 0;
  g_sabotage_pending = 0;
  int ok = 1;
  if (function->instruction_count != snapshot->instruction_count ||
      !irv_snapshot_matches(function, snapshot)) {
    g_apps_checked++;
    IRSmtReport smt;
    double smt_start = irv_now_ms();
    irv_check_smt(function, snapshot, &smt);
    double smt_ms = irv_now_ms() - smt_start;
    if (smt.verdict == IR_SMT_UNKNOWN && irv_stats_enabled()) {
      irv_note_smt_reason(smt.why);
    }
    if (irv_stats_level() > 1) {
      fprintf(stderr, "verify-check %9.1f ms smt %s %s %zu insns verdict %d %s\n",
              smt_ms, stage ? stage : "?",
              function->name ? function->name : "?",
              function->instruction_count, (int)smt.verdict,
              smt.verdict == IR_SMT_UNKNOWN ? smt.why : "");
    }
    IRVCheckResult result;
    IRVCheckOutcome outcome = IRV_CHECK_VALIDATED;
    if (smt.verdict == IR_SMT_PROVED) {
      g_apps_proved++;
    } else {
      if (smt.verdict == IR_SMT_REFUTED) {
        outcome = irv_confirm_refutation(function, snapshot, &smt, stage,
                                         &result);
        g_apps_smt_unconfirmed += outcome != IRV_CHECK_DIVERGED;
      }
      if (outcome != IRV_CHECK_DIVERGED) {
        double run_start = irv_now_ms();
        outcome = irv_check_function(g_program, function, snapshot, &result,
                                     0);
        if (irv_stats_level() > 1) {
          fprintf(stderr, "verify-check %9.1f ms run %s %s\n",
                  irv_now_ms() - run_start, stage ? stage : "?",
                  function->name ? function->name : "?");
        }
      }
    }
    if (outcome == IRV_CHECK_DIVERGED && irv_restore(function, snapshot)) {
      irv_report_divergence(function, stage, &result);
      g_divergences++;
      g_default_mode = 0;
      ok = run(function);
      g_default_mode = 1;
    } else {
      g_apps_validated++;
    }
  }
  ir_verify_snapshot_free(snapshot);
  return ok;
}

void ir_verify_end_program(void) {
  if (!g_active) {
    return;
  }
  if (g_default_mode && g_divergences == 0) {
    if (irv_stats_enabled()) {
      fprintf(stderr,
              "verify: %lld stage checks, %lld proved, %lld refuted and not "
              "reproduced\n",
              g_apps_checked, g_apps_proved, g_apps_smt_unconfirmed);
      for (size_t i = 0; i < g_smt_reason_count; i++) {
        fprintf(stderr, "  smt skipped %lld: %s\n", g_smt_reason_counts[i],
                g_smt_reasons[i]);
      }
      g_smt_reason_count = 0;
    }
    irv_take_cache_clear();
    g_active = 0;
    g_program = NULL;
    return;
  }
  const char *bold = irv_color() ? "\x1b[1m" : "";
  const char *green = irv_color() ? "\x1b[32m\x1b[1m" : "";
  const char *red = irv_color() ? "\x1b[31m\x1b[1m" : "";
  const char *dim = irv_color() ? "\x1b[36m" : "";
  const char *reset = irv_color() ? "\x1b[0m" : "";

  long long skipped = g_apps_unverifiable + g_apps_no_input;
  int complete = skipped == 0 && g_apps_smt_unconfirmed == 0 &&
                 g_skip_note_count == 0;
  fprintf(stderr, "\n%stranslation validation%s: ", bold, reset);
  if (g_divergences == 0 && complete) {
    fprintf(stderr,
            "%sOK%s - %lld pass applications validated on %d input sets each",
            green, reset, g_apps_validated, IRV_INPUT_RUNS);
  } else if (g_divergences == 0) {
    fprintf(stderr,
            "no divergence in the %lld pass applications validated on %d "
            "input sets each, and %lld application%s or function%s not "
            "validated",
            g_apps_validated, IRV_INPUT_RUNS,
            skipped + (long long)g_skip_note_count,
            skipped + (long long)g_skip_note_count == 1 ? "" : "s",
            skipped + (long long)g_skip_note_count == 1 ? "" : "s");
  } else {
    fprintf(stderr, "%s%lld MISCOMPILE%s CAUGHT & QUARANTINED%s (%lld validated)",
            red, g_divergences, g_divergences == 1 ? "" : "S", reset,
            g_apps_validated);
    if (skipped > 0) {
      fprintf(stderr, "; %lld skipped", skipped);
    }
  }
  fprintf(stderr, "\n");
  if (g_apps_proved > 0) {
    fprintf(stderr,
            "  %sproved%s: %lld of the validated applications hold for every "
            "input, by SMT proof with a checked refutation\n",
            dim, reset, g_apps_proved);
  }
  if (g_apps_smt_unconfirmed > 0) {
    fprintf(stderr,
            "  %snot reproduced%s: the SMT solver refuted %lld applications "
            "that the interpreter then ran clean on the solver's inputs\n",
            dim, reset, g_apps_smt_unconfirmed);
  }
  for (size_t i = 0; i < g_skip_note_count; i++) {
    fprintf(stderr, "  %snot validated%s: %s (%s)\n", dim, reset,
            g_skip_notes[i].function_name, g_skip_notes[i].reason);
  }
  if (irv_stats_enabled()) {
    fprintf(stderr,
            "  %sverify stats%s: snapshots %.0f ms (%lld copies, %lld cache "
            "hits), machine setup %.0f ms, before-runs %.0f ms (%lld), "
            "after-runs %.0f ms (%lld)\n",
            dim, reset, g_ms_snapshot, g_n_snapshot, g_n_snap_hits, g_ms_setup,
            g_ms_before, g_n_before, g_ms_after, g_n_after);
    for (size_t i = 0; i < g_smt_reason_count; i++) {
      fprintf(stderr, "  %ssmt skipped%s %lld: %s\n", dim, reset,
              g_smt_reason_counts[i], g_smt_reasons[i]);
    }
    g_smt_reason_count = 0;
    g_ms_snapshot = g_ms_before = g_ms_after = g_ms_setup = 0;
    g_n_snapshot = g_n_before = g_n_after = g_n_snap_hits = 0;
  }
  irv_take_cache_clear();
  g_active = 0;
  g_program = NULL;
}
