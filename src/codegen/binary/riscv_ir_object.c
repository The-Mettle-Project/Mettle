#include "codegen/binary/riscv_elf.h"
#include "codegen/binary/riscv_image.h"
#include "codegen/binary/riscv_ir_internal.h"
#include "codegen/target.h"
#include "common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *rv_hosted_alias(const char *name) {
  static const char *const aliases[][2] = {
      {"malloc", "mettle_heap_alloc"},
      {"calloc", "mettle_heap_calloc"},
      {"realloc", "mettle_heap_realloc"},
      {"free", "mettle_heap_free"},
      {"memcmp", "mettle_linux_memcmp"},
      {"strlen", "mettle_linux_strlen"},
      {"strchr", "mettle_linux_strchr"},
      {"strcmp", "mettle_linux_strcmp"},
      {"strncmp", "mettle_linux_strncmp"},
      {"strcpy", "mettle_linux_strcpy"},
      {"strcat", "mettle_linux_strcat"},
      {"atoi", "mettle_linux_atoi"},
      {"atol", "mettle_linux_atol"},
      {"strtol", "mettle_linux_strtol"},
      {"strtoul", "mettle_linux_strtoul"},
      {"strtoll", "mettle_linux_strtoll"},
      {"strtoull", "mettle_linux_strtoull"},
      {"strrchr", "mettle_linux_strrchr"},
      {"strncpy", "mettle_linux_strncpy"},
      {"fgetc", "mettle_linux_fgetc"},
      {"getc", "mettle_linux_fgetc"},
      {"mettle_errno_location", "mettle_linux_errno_location"},
      {"putchar", "mettle_linux_putchar"},
      {"puts", "mettle_linux_puts"},
      {"getchar", "mettle_linux_getchar"},
      {"fopen", "mettle_linux_fopen"},
      {"fclose", "mettle_linux_fclose"},
      {"fread", "mettle_linux_fread"},
      {"fwrite", "mettle_linux_fwrite"},
      {"fputs", "mettle_linux_fputs"},
      {"fputc", "mettle_linux_fputc"},
      {"fgets", "mettle_linux_fgets"},
      {"fflush", "mettle_linux_fflush"},
      {"fseek", "mettle_linux_fseek"},
      {"ftell", "mettle_linux_ftell"},
      {"_fseeki64", "mettle_linux_fseek"},
      {"_ftelli64", "mettle_linux_ftell"},
      {"remove", "mettle_linux_remove"},
      {"getenv", "mettle_linux_getenv"},
      {"putenv", "mettle_linux_putenv"},
      {"__acrt_iob_func", "mettle_linux_iob"},
      {"exit", "mettle_linux_exit"},
      {"_exit", "mettle_linux_exit"},
      {"abort", "mettle_linux_abort"},
      {"printf", "mettle_linux_printf"},
      {"fprintf", "mettle_linux_fprintf"},
      {"sprintf", "mettle_linux_sprintf"},
      {"snprintf", "mettle_linux_snprintf"},
      {"vprintf", "mettle_linux_vprintf"},
      {"vfprintf", "mettle_linux_vfprintf"},
      {"vsprintf", "mettle_linux_vsprintf"},
      {"vsnprintf", "mettle_linux_vsnprintf"},
      {"mettle_setjmp", "mettle_linux_setjmp"},
      {"setjmp", "mettle_linux_setjmp"},
      {"_setjmp", "mettle_linux_setjmp"},
      {"mettle_longjmp", "mettle_linux_longjmp"},
      {"longjmp", "mettle_linux_longjmp"},
      {"_longjmp", "mettle_linux_longjmp"},
      {"scanf", "mettle_linux_scanf"},
      {"fscanf", "mettle_linux_fscanf"},
      {"sscanf", "mettle_linux_sscanf"},
      {"vscanf", "mettle_linux_vscanf"},
      {"vfscanf", "mettle_linux_vfscanf"},
      {"vsscanf", "mettle_linux_vsscanf"},
      {"strtod", "mettle_linux_strtod"},
      {"atof", "mettle_linux_atof"},
      {"ungetc", "mettle_linux_ungetc"},
      {"wcslen", "mettle_linux_wcslen"},
      {"wcscpy", "mettle_linux_wcscpy"},
      {"wcscmp", "mettle_linux_wcscmp"},
      {"wcsncmp", "mettle_linux_wcsncmp"},
      {"wcsncpy", "mettle_linux_wcsncpy"},
      {"wcscat", "mettle_linux_wcscat"},
      {"wcsncat", "mettle_linux_wcsncat"},
      {"wcschr", "mettle_linux_wcschr"},
      {"wcsrchr", "mettle_linux_wcsrchr"},
      {"wcsstr", "mettle_linux_wcsstr"},
      {"wmemcpy", "mettle_linux_wmemcpy"},
      {"wmemmove", "mettle_linux_wmemmove"},
      {"wmemset", "mettle_linux_wmemset"},
      {"wmemcmp", "mettle_linux_wmemcmp"},
      {"wmemchr", "mettle_linux_wmemchr"}};
  size_t i;
  if (!name) {
    return NULL;
  }
  for (i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
    if (strcmp(name, aliases[i][0]) == 0) {
      return aliases[i][1];
    }
  }
  return NULL;
}

const char *rv_libm_alias(const char *name) {
  static const char *const aliases[][2] = {
      {"sqrt", "__mettle_m_sqrt"},
      {"fabs", "__mettle_m_fabs"},
      {"floor", "__mettle_m_floor"},
      {"ceil", "__mettle_m_ceil"},
      {"trunc", "__mettle_m_trunc"},
      {"round", "__mettle_m_round"},
      {"fmod", "__mettle_m_fmod"},
      {"exp", "__mettle_m_exp"},
      {"exp2", "__mettle_m_exp2"},
      {"expm1", "__mettle_m_expm1"},
      {"log", "__mettle_m_log"},
      {"log2", "__mettle_m_log2"},
      {"log10", "__mettle_m_log10"},
      {"log1p", "__mettle_m_log1p"},
      {"cbrt", "__mettle_m_cbrt"},
      {"sin", "__mettle_m_sin"},
      {"cos", "__mettle_m_cos"},
      {"tan", "__mettle_m_tan"},
      {"asin", "__mettle_m_asin"},
      {"acos", "__mettle_m_acos"},
      {"atan", "__mettle_m_atan"},
      {"atan2", "__mettle_m_atan2"},
      {"sinh", "__mettle_m_sinh"},
      {"cosh", "__mettle_m_cosh"},
      {"tanh", "__mettle_m_tanh"},
      {"asinh", "__mettle_m_asinh"},
      {"acosh", "__mettle_m_acosh"},
      {"atanh", "__mettle_m_atanh"},
      {"pow", "__mettle_m_pow"},
      {"hypot", "__mettle_m_hypot"},
      {"copysign", "__mettle_m_copysign"},
      {"fmin", "__mettle_m_fmin"},
      {"fmax", "__mettle_m_fmax"},
      {"ldexp", "__mettle_m_ldexp"},
      {"frexp", "__mettle_m_frexp"},
      {"modf", "__mettle_m_modf"},
      {"sqrtf", "__mettle_m_sqrtf"},
      {"fabsf", "__mettle_m_fabsf"},
      {"floorf", "__mettle_m_floorf"},
      {"ceilf", "__mettle_m_ceilf"},
      {"truncf", "__mettle_m_truncf"},
      {"roundf", "__mettle_m_roundf"},
      {"fmodf", "__mettle_m_fmodf"},
      {"expf", "__mettle_m_expf"},
      {"exp2f", "__mettle_m_exp2f"},
      {"expm1f", "__mettle_m_expm1f"},
      {"logf", "__mettle_m_logf"},
      {"log2f", "__mettle_m_log2f"},
      {"log10f", "__mettle_m_log10f"},
      {"log1pf", "__mettle_m_log1pf"},
      {"cbrtf", "__mettle_m_cbrtf"},
      {"sinf", "__mettle_m_sinf"},
      {"cosf", "__mettle_m_cosf"},
      {"tanf", "__mettle_m_tanf"},
      {"asinf", "__mettle_m_asinf"},
      {"acosf", "__mettle_m_acosf"},
      {"atanf", "__mettle_m_atanf"},
      {"atan2f", "__mettle_m_atan2f"},
      {"sinhf", "__mettle_m_sinhf"},
      {"coshf", "__mettle_m_coshf"},
      {"tanhf", "__mettle_m_tanhf"},
      {"asinhf", "__mettle_m_asinhf"},
      {"acoshf", "__mettle_m_acoshf"},
      {"atanhf", "__mettle_m_atanhf"},
      {"powf", "__mettle_m_powf"},
      {"hypotf", "__mettle_m_hypotf"},
      {"copysignf", "__mettle_m_copysignf"},
      {"fminf", "__mettle_m_fminf"},
      {"fmaxf", "__mettle_m_fmaxf"},
      {"ldexpf", "__mettle_m_ldexpf"},
      {"frexpf", "__mettle_m_frexpf"},
      {"modff", "__mettle_m_modff"},
      {"fma", "__mettle_m_fma"},
      {"fmaf", "__mettle_m_fmaf"},
      {"erf", "__mettle_m_erf"},
      {"erfc", "__mettle_m_erfc"},
      {"lgamma", "__mettle_m_lgamma"},
      {"tgamma", "__mettle_m_tgamma"},
      {"erff", "__mettle_m_erff"},
      {"erfcf", "__mettle_m_erfcf"},
      {"lgammaf", "__mettle_m_lgammaf"},
      {"tgammaf", "__mettle_m_tgammaf"}};
  size_t i;
  if (!name) {
    return NULL;
  }
  for (i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
    if (strcmp(name, aliases[i][0]) == 0) {
      return aliases[i][1];
    }
  }
  return NULL;
}

const char *rv_hosted_call_alias(const char *name) {
  static const char *const aliases[][2] = {
      {"mettle_thread_create", "mettle_linux_thread_create"},
      {"mettle_thread_wait", "mettle_linux_thread_wait"},
      {"mettle_thread_close", "mettle_linux_thread_close"},
      {"mettle_thread_current_id", "mettle_linux_thread_current_id"},
      {"mettle_thread_sleep_ms", "mettle_linux_sleep_ms"},
      {"mettle_mutex_create", "mettle_linux_mutex_create"},
      {"mettle_mutex_wait", "mettle_linux_mutex_wait"},
      {"mettle_mutex_release", "mettle_linux_mutex_release"},
      {"mettle_mutex_close", "mettle_linux_mutex_close"},
      {"pthread_create", "mettle_linux_pthread_create"},
      {"pthread_join", "mettle_linux_pthread_join"},
      {"pthread_detach", "mettle_linux_pthread_detach"},
      {"pthread_self", "mettle_linux_pthread_self"},
      {"pthread_mutex_init", "mettle_linux_pthread_mutex_init"},
      {"pthread_mutex_destroy", "mettle_linux_pthread_mutex_destroy"},
      {"pthread_mutex_lock", "mettle_linux_pthread_mutex_lock"},
      {"pthread_mutex_trylock", "mettle_linux_pthread_mutex_trylock"},
      {"pthread_mutex_unlock", "mettle_linux_pthread_mutex_unlock"},
      {"posix_yield", "mettle_linux_yield"},
      {"posix_cas_i32", "mettle_linux_posix_cas"},
      {"posix_atomic_exchange_i32", "mettle_linux_posix_exchange"},
      {"posix_get_errno", "mettle_linux_get_errno"},
      {"clock_gettime", "mettle_linux_clock_gettime"},
      {"nanosleep", "mettle_linux_nanosleep"},
      {"mettle_swap_stage", "mettle_linux_swap_stage"},
      {"mettle_swap_apply", "mettle_linux_swap_apply"},
      {"mettle_swap_pending", "mettle_linux_swap_pending"},
      {"mettle_swap_discard", "mettle_linux_swap_discard"},
      {"socket", "mettle_linux_socket"},
      {"bind", "mettle_linux_bind"},
      {"listen", "mettle_linux_listen"},
      {"accept", "mettle_linux_accept"},
      {"connect", "mettle_linux_connect"},
      {"send", "mettle_linux_send"},
      {"recv", "mettle_linux_recv"},
      {"sendto", "mettle_linux_sendto"},
      {"recvfrom", "mettle_linux_recvfrom"},
      {"setsockopt", "mettle_linux_setsockopt"},
      {"shutdown", "mettle_linux_shutdown"},
      {"close", "mettle_linux_close"},
      {"htons", "mettle_linux_htons"},
      {"ntohs", "mettle_linux_htons"},
      {"htonl", "mettle_linux_htonl"},
      {"ntohl", "mettle_linux_htonl"},
      {"inet_addr", "mettle_linux_inet_addr"}};
  size_t i;
  for (i = 0; name && i < sizeof(aliases) / sizeof(aliases[0]); i++) {
    if (strcmp(name, aliases[i][0]) == 0) {
      return aliases[i][1];
    }
  }
  return NULL;
}

static int ro_is_runtime_source(const RvProgram *p, const char *file) {
  size_t i;
  if (!file) {
    return 0;
  }
  for (i = 0; i < p->object->runtime_source_count; i++) {
    if (strstr(file, p->object->runtime_sources[i])) {
      return 1;
    }
  }
  return 0;
}

static int ro_is_carried(const RvProgram *p, const IRFunction *fn) {
  return p->object && p->object->library && fn->location.filename &&
         mettle_path_find(fn->location.filename, "std/rt/softfloat") != NULL;
}

int rv_object_skips(const RvProgram *p, const IRFunction *fn) {
  return p->object && p->object->library && !ro_is_carried(p, fn) &&
         ro_is_runtime_source(p, fn->location.filename);
}

static int ro_function_is_public(const RvProgram *p, const RvFnInfo *info) {
  const char *name = info->fn->name;
  if (ro_is_carried(p, info->fn)) {
    return 0;
  }
  return info->fn->is_exported || (info->symbol && info->symbol->is_exported) ||
         strcmp(name, "main") == 0 || strcmp(name, "_start") == 0;
}

void rv_object_roots(RvProgram *p,
                     void (*mark)(RvProgram *p, void *work, const char *name),
                     void *work) {
  size_t i;
  mark(p, work, "_start");
  mark(p, work, "main");
  if (riscv_image_crash()) {
    mark(p, work, "mettle_crash_start");
  }
  for (i = 0; i < p->object->root_count; i++) {
    mark(p, work, p->object->roots[i]);
  }
  for (i = 0; i < p->object->c_name_count; i++) {
    mark(p, work, p->object->c_names[2 * i + 1]);
  }
  if (!p->object->library && !p->object->export_all) {
    return;
  }
  for (i = 0; i < p->fn_count; i++) {
    if (ro_function_is_public(p, &p->fns[i])) {
      mark(p, work, p->fns[i].fn->name);
    }
  }
  for (i = 0; i < p->global_count; i++) {
    const IRModuleSymbol *symbol = p->globals[i].symbol;
    if (symbol->is_exported && !symbol->is_extern) {
      mark(p, work, symbol->name);
    }
  }
}

static const char *ro_function_name(const RvFnInfo *info) {
  return info->symbol ? rv_link_name(info->symbol) : info->fn->name;
}

static BinarySymbol *ro_symbol(RvProgram *p, const char *name) {
  const BinarySymbol *found = binary_emitter_find_symbol(p->emitter, name);
  return found ? &p->emitter->symbols[found - p->emitter->symbols] : NULL;
}

static int ro_is_shared(const RvProgram *p, const char *file) {
  const char *root = p->object->shared_root;
  return root && file && !ro_is_runtime_source(p, file) &&
         strcmp(file, root) != 0;
}

static void ro_bind(RvProgram *p) {
  size_t i;
  for (i = 0; i < p->fn_count; i++) {
    BinarySymbol *symbol;
    const IRFunction *fn = p->fns[i].fn;
    if (p->fns[i].label < 0) {
      continue;
    }
    symbol = ro_symbol(p, ro_function_name(&p->fns[i]));
    if (symbol && !ro_function_is_public(p, &p->fns[i])) {
      symbol->binding = BINARY_SYMBOL_LOCAL;
    } else if (symbol && strcmp(fn->name, "main") != 0 &&
               ro_is_shared(p, fn->location.filename)) {
      symbol->binding = BINARY_SYMBOL_WEAK;
    }
  }
  for (i = 0; i < p->global_count; i++) {
    const IRModuleSymbol *global = p->globals[i].symbol;
    BinarySymbol *symbol;
    if (!p->globals[i].referenced || global->is_extern) {
      continue;
    }
    symbol = ro_symbol(p, rv_link_name(global));
    if (symbol && ro_is_shared(p, global->source_file)) {
      symbol->binding = BINARY_SYMBOL_WEAK;
    } else if (symbol && !global->is_exported) {
      symbol->binding = BINARY_SYMBOL_LOCAL;
    }
  }
}

static int ro_compare_offsets(const void *a, const void *b) {
  const BinarySymbol *x = *(const BinarySymbol *const *)a;
  const BinarySymbol *y = *(const BinarySymbol *const *)b;
  if (x->value != y->value) {
    return x->value < y->value ? -1 : 1;
  }
  return 0;
}

static int ro_size_functions(RvProgram *p, size_t text) {
  const BinarySection *section =
      binary_emitter_get_section_const(p->emitter, text);
  BinarySymbol **order;
  size_t count = 0;
  size_t i;
  order = calloc(p->emitter->symbol_count + 1, sizeof(*order));
  if (!order || !section) {
    free(order);
    return 0;
  }
  for (i = 0; i < p->emitter->symbol_count; i++) {
    if (p->emitter->symbols[i].section_index == text) {
      order[count++] = &p->emitter->symbols[i];
    }
  }
  qsort(order, count, sizeof(*order), ro_compare_offsets);
  for (i = 0; i < count; i++) {
    size_t end = section->size;
    size_t k;
    for (k = i + 1; k < count; k++) {
      if (order[k]->value > order[i]->value) {
        end = order[k]->value;
        break;
      }
    }
    order[i]->size = end - order[i]->value;
  }
  free(order);
  return 1;
}

static int ro_rename_targets(RvProgram *p) {
  size_t i;
  for (i = 0; i < p->emitter->relocation_count; i++) {
    BinaryRelocation *r = &p->emitter->relocations[i];
    const char *alias;
    char *renamed;
    if (binary_emitter_find_symbol(p->emitter, r->symbol_name)) {
      continue;
    }
    alias = rv_hosted_alias(r->symbol_name);
    alias = alias ? alias : rv_hosted_call_alias(r->symbol_name);
    if (!alias || (!p->object->library &&
                   !binary_emitter_find_symbol(p->emitter, alias))) {
      continue;
    }
    renamed = mettle_strdup(alias);
    if (!renamed) {
      return 0;
    }
    free(r->symbol_name);
    r->symbol_name = renamed;
  }
  return 1;
}

static size_t ro_private_prefix(const char *name) {
  const char *end;
  if (!name || strncmp(name, "__import_", 9) != 0) {
    return 0;
  }
  end = strchr(name + 9, '_');
  return end ? (size_t)(end - name) + 1 : 0;
}

static int ro_is_runtime_private(const RvProgram *p, const char *name) {
  size_t prefix = ro_private_prefix(name);
  size_t i;
  if (!prefix) {
    return 0;
  }
  for (i = 0; i < p->prog->function_count; i++) {
    const IRFunction *fn = p->prog->functions[i];
    if (fn && fn->name && rv_object_skips(p, fn) &&
        strncmp(fn->name, name, prefix) == 0) {
      return 1;
    }
  }
  return 0;
}

static int ro_refuse_runtime(const char *name, char *error,
                             size_t error_capacity) {
  if (error && error_capacity) {
    snprintf(error, error_capacity,
             "'%s' is private to the runtime, which an object compiled "
             "without --build does not carry; the object would need its own "
             "copy of the runtime's state",
             name);
  }
  return 0;
}

static int ro_check_library(const RvProgram *p, char *error,
                            size_t error_capacity) {
  size_t i;
  if (!p->object->library) {
    return 1;
  }
  for (i = 0; i < p->emitter->relocation_count; i++) {
    const char *name = p->emitter->relocations[i].symbol_name;
    if (!binary_emitter_find_symbol(p->emitter, name) &&
        ro_is_runtime_private(p, name)) {
      return ro_refuse_runtime(name, error, error_capacity);
    }
  }
  for (i = 0; i < p->global_count; i++) {
    const IRModuleSymbol *global = p->globals[i].symbol;
    if (p->globals[i].referenced && !global->is_extern &&
        ro_is_runtime_private(p, global->name)) {
      return ro_refuse_runtime(global->name, error, error_capacity);
    }
  }
  return 1;
}

static int ro_write(RvProgram *p, unsigned flags, const char *path,
                    char *error, size_t error_capacity) {
  RiscvElfBuffer attributes;
  int ok;
  if (!p->object->library) {
    return riscv_elf_write_object(p->emitter, p->xlen, flags, NULL,
                                  p->object->split, path, error,
                                  error_capacity);
  }
  riscv_elf_buffer_init(&attributes);
  ok = rv_image_attributes(p, &attributes);
  if (!ok && error && error_capacity) {
    snprintf(error, error_capacity, "out of memory writing the attributes");
  }
  ok = ok && riscv_elf_write_object(p->emitter, p->xlen, flags, &attributes,
                                    p->object->split, path, error,
                                    error_capacity);
  riscv_elf_buffer_free(&attributes);
  return ok;
}

const char *riscv_ir_c_alias(const char *name) {
  const char *alias = rv_hosted_alias(name);
  alias = alias ? alias : rv_hosted_call_alias(name);
  return alias ? alias : rv_libm_alias(name);
}

static int ro_c_names(RvProgram *p) {
  size_t i;
  for (i = 0; i < p->object->c_name_count; i++) {
    const char *name = p->object->c_names[2 * i];
    const char *target = p->object->c_names[2 * i + 1];
    const BinarySymbol *own = binary_emitter_find_symbol(p->emitter, name);
    const BinarySymbol *body = binary_emitter_find_symbol(p->emitter, target);
    BinarySymbol copy;
    if ((own && own->binding != BINARY_SYMBOL_EXTERNAL) || !body ||
        body->binding == BINARY_SYMBOL_EXTERNAL ||
        body->binding == BINARY_SYMBOL_LOCAL) {
      continue;
    }
    copy = *body;
    if (!binary_emitter_define_symbol(p->emitter, name, BINARY_SYMBOL_WEAK,
                                      copy.section_index, copy.value,
                                      copy.size)) {
      return 0;
    }
  }
  return 1;
}

static int ro_mark(RvProgram *p, const RvRoutine *r) {
  return !r->used || r->label < 0 || riscv_emit_mark_start(p->e, r->label);
}

int rv_object_mark(RvProgram *p) {
  int ok = 1;
  size_t i;
  if (!p->object || !p->object->split) {
    return 1;
  }
  for (i = 0; ok && i < p->fn_count; i++) {
    ok = p->fns[i].label < 0 || riscv_emit_mark_start(p->e, p->fns[i].label);
  }
  for (i = 0; ok && i < RV_ATOMIC_COUNT; i++) {
    ok = ro_mark(p, &p->atomic[i]);
  }
  for (i = 0; ok && i < RV_SOFT_COUNT; i++) {
    ok = ro_mark(p, &p->soft[i]);
  }
  return ok &&
         (p->vector_label < 0 ||
          riscv_emit_mark_start(p->e, p->vector_label)) &&
         ro_mark(p, &p->udiv) && ro_mark(p, &p->sdiv) &&
         ro_mark(p, &p->copy) && ro_mark(p, &p->fill) &&
         ro_mark(p, &p->move) && ro_mark(p, &p->keep_fill) &&
         ro_mark(p, &p->keep_copy);
}

static const BinarySymbol *ro_holder(const RvProgram *p, size_t text,
                                     size_t offset) {
  const BinarySymbol *best = NULL;
  size_t i;
  for (i = 0; i < p->emitter->symbol_count; i++) {
    const BinarySymbol *s = &p->emitter->symbols[i];
    if (s->binding == BINARY_SYMBOL_EXTERNAL || s->section_index != text ||
        s->value > offset) {
      continue;
    }
    if (!best || s->value > best->value) {
      best = s;
    }
  }
  return best;
}

static int ro_is_start(const RvProgram *p, size_t offset) {
  size_t i;
  for (i = 0; i < p->e->start_count; i++) {
    if (riscv_label_offset(p->e, p->e->starts[i]) == offset) {
      return 1;
    }
  }
  return 0;
}

static int ro_starts_checked(const RvProgram *p, size_t text, char *error,
                             size_t error_capacity) {
  size_t i;
  for (i = 0; i < p->emitter->symbol_count; i++) {
    const BinarySymbol *s = &p->emitter->symbols[i];
    if (s->binding != BINARY_SYMBOL_EXTERNAL && s->section_index == text &&
        !ro_is_start(p, s->value)) {
      if (error && error_capacity) {
        snprintf(error, error_capacity,
                 "'%s' does not start a function, so its code cannot have "
                 "a section of its own",
                 s->name);
      }
      return 0;
    }
  }
  return 1;
}

static BinaryRelocationKind ro_label_kind(RiscvRelocKind kind) {
  if (kind == RISCV_RELOC_JAL) {
    return BINARY_RELOCATION_RISCV_JAL;
  }
  return kind == RISCV_RELOC_CALL ? BINARY_RELOCATION_RISCV_CALL
                                  : BINARY_RELOCATION_RISCV_PCREL_I;
}

static int ro_compare_sites(const void *a, const void *b) {
  const BinaryRelocation *x = a;
  const BinaryRelocation *y = b;
  if (x->section_index != y->section_index) {
    return x->section_index < y->section_index ? -1 : 1;
  }
  return x->offset < y->offset ? -1 : x->offset > y->offset;
}

static int ro_label_relocations(RvProgram *p, size_t text, char *error,
                                size_t error_capacity) {
  size_t i;
  if (!p->object->split) {
    return 1;
  }
  if (!ro_starts_checked(p, text, error, error_capacity)) {
    return 0;
  }
  for (i = 0; i < p->e->reloc_count; i++) {
    const RiscvReloc *r = &p->e->relocs[i];
    size_t target;
    const BinarySymbol *holder;
    if (r->label < 0) {
      continue;
    }
    target = riscv_label_offset(p->e, r->label);
    holder = ro_holder(p, text, target);
    if (!holder || !binary_emitter_add_relocation(
                       p->emitter, text, r->offset, ro_label_kind(r->kind),
                       holder->name, (int32_t)(target - holder->value))) {
      if (error && error_capacity) {
        snprintf(error, error_capacity,
                 "no function holds the code at offset %zu", target);
      }
      return 0;
    }
  }
  qsort(p->emitter->relocations, p->emitter->relocation_count,
        sizeof(*p->emitter->relocations), ro_compare_sites);
  return 1;
}

int rv_object_finish(RvProgram *p, size_t text, const char *path, char *error,
                     size_t error_capacity) {
  unsigned flags =
      ((riscv_emit_extensions(p->e) & RISCV_EXT_C) ? RISCV_ELF_FLAG_RVC : 0) |
      ((riscv_emit_extensions(p->e) & RISCV_EXT_E) ? RISCV_ELF_FLAG_RVE : 0) |
      (mtlc_target_riscv_float_abi() == 64   ? 0x4u
       : mtlc_target_riscv_float_abi() == 32 ? 0x2u
                                             : 0u);
  ro_bind(p);
  if (!ro_size_functions(p, text) || !ro_rename_targets(p) ||
      !ro_c_names(p)) {
    if (error && error_capacity) {
      snprintf(error, error_capacity, "out of memory finishing the object");
    }
    return 0;
  }
  if (!ro_check_library(p, error, error_capacity) ||
      !ro_label_relocations(p, text, error, error_capacity)) {
    return 0;
  }
  if (error && error_capacity) {
    error[0] = '\0';
  }
  return ro_write(p, flags, path, error, error_capacity);
}
