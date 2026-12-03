#include "codegen/binary/riscv_annotate.h"
#include "codegen/binary/riscv_explain.h"
#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_image.h"
#include "codegen/binary/riscv_ir_internal.h"
#include "codegen/binary/riscv_mir.h"
#include "codegen/binary/riscv_mir_objective.h"
#include "codegen/binary/riscv_verify.h"
#include "codegen/binary/riscv_profile.h"
#include "codegen/binary/riscv_stack.h"
#include "codegen/flat_emitter.h"
#include "codegen/target.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *rv_link_name(const IRModuleSymbol *symbol) {
  if (!symbol) {
    return NULL;
  }
  return symbol->link_name && symbol->link_name[0] ? symbol->link_name
                                                   : symbol->name;
}

const IRModuleSymbol *rv_module_function(const RvProgram *p,
                                         const char *name) {
  const IRModuleSymbol *symbol;
  if (!name) {
    return NULL;
  }
  symbol = ir_program_lookup_symbol(p->prog, name);
  return symbol && symbol->kind == IR_MODSYM_FUNCTION ? symbol : NULL;
}

static const char *rv_runtime_alias(const char *name) {
  static const char *const aliases[][2] = {
      {"memcmp", "mettle_bare_memcmp"},   {"strlen", "mettle_bare_strlen"},
      {"strchr", "mettle_bare_strchr"},   {"strcmp", "mettle_bare_strcmp"},
      {"malloc", "mettle_heap_alloc"},    {"calloc", "mettle_heap_calloc"},
      {"realloc", "mettle_heap_realloc"}, {"free", "mettle_heap_free"},
      {"putchar", "mettle_bare_putchar"}, {"puts", "mettle_bare_puts"},
      {"fputs", "mettle_bare_fputs"},     {"fputc", "mettle_bare_fputc"},
      {"fwrite", "mettle_bare_fwrite"},   {"fflush", "mettle_bare_fflush"},
      {"exit", "mettle_bare_exit"},       {"abort", "mettle_bare_abort"},
      {"malloc_trim", "mettle_linux_malloc_trim"},
      {"mettle_alloc_report", "mettle_linux_alloc_report"}};
  size_t i;
  for (i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
    if (strcmp(name, aliases[i][0]) == 0) {
      return aliases[i][1];
    }
  }
  return NULL;
}

size_t riscv_ir_call_aliases(const char *name, const char **out,
                             size_t capacity) {
  const char *found[2];
  size_t count = 0;
  size_t i;
  if (!name) {
    return 0;
  }
  found[0] = rv_runtime_alias(name);
  found[1] = rv_hosted_alias(name);
  for (i = 0; i < 2; i++) {
    if (found[i] && count < capacity) {
      out[count++] = found[i];
    }
  }
  return count;
}

size_t riscv_ir_call_only_aliases(const char *name, const char **out,
                                  size_t capacity) {
  const char *alias = rv_hosted_call_alias(name);
  if (!alias) {
    alias = rv_libm_alias(name);
  }
  if (!alias || capacity == 0) {
    return 0;
  }
  out[0] = alias;
  return 1;
}

static int rv_fn_slot_as(const RvProgram *p, const char *name, int *index,
                         int call) {
  const IRModuleSymbol *symbol;
  int global;
  const char *link;
  const char *alias;
  if (rv_map_get(&p->fn_index, name, index)) {
    return 1;
  }
  if (rv_map_get(&p->global_index, name, &global)) {
    return 0;
  }
  symbol = rv_module_function(p, name);
  link = symbol && symbol->is_extern ? rv_link_name(symbol) : name;
  if (strcmp(link, name) != 0 && rv_map_get(&p->fn_index, link, index)) {
    return 1;
  }
  alias = rv_runtime_alias(link);
  if (alias && rv_map_get(&p->fn_index, alias, index)) {
    return 1;
  }
  alias = rv_hosted_alias(link);
  if (alias && rv_map_get(&p->fn_index, alias, index)) {
    return 1;
  }
  if (!call && !(symbol && symbol->is_extern)) {
    return 0;
  }
  alias = rv_hosted_call_alias(link);
  if (!alias) {
    alias = rv_libm_alias(link);
  }
  return alias && rv_map_get(&p->fn_index, alias, index);
}

static int rv_fn_slot(const RvProgram *p, const char *name, int *index) {
  return rv_fn_slot_as(p, name, index, 1);
}

RvFnInfo *rv_find_fn(const RvProgram *p, const char *name) {
  int index;
  if (!name || !rv_fn_slot(p, name, &index)) {
    return NULL;
  }
  return &p->fns[index];
}

static int rv_error(char *error, size_t capacity, const char *fmt, ...) {
  va_list args;
  if (error && capacity) {
    va_start(args, fmt);
    vsnprintf(error, capacity, fmt, args);
    va_end(args);
  }
  return 0;
}

static int rv_has_body(const IRFunction *fn) {
  return fn && fn->instruction_count > 0 && !fn->is_kernel;
}

static void rv_link_alternatives(RvProgram *p) {
  size_t i;
  for (i = 0; i < p->fn_count; i++) {
    const char *of = p->fns[i].fn->alternative_of;
    int index;
    if (!of) {
      continue;
    }
    p->fns[i].is_alt = 1;
    if (!rv_map_get(&p->fn_index, of, &index) || p->fns[index].is_alt ||
        p->fns[index].fn->alternative_of) {
      continue;
    }
    while (p->fns[index].alt) {
      index = (int)p->fns[index].alt - 1;
    }
    p->fns[index].alt = i + 1;
  }
}

static int rv_index_program(RvProgram *p) {
  size_t i;
  p->fns = calloc(p->prog->function_count + 1, sizeof(*p->fns));
  p->globals = calloc(p->prog->module_symbol_count + 1, sizeof(*p->globals));
  if (!p->fns || !p->globals ||
      !rv_map_init(&p->fn_index, p->prog->function_count) ||
      !rv_map_init(&p->global_index, p->prog->module_symbol_count)) {
    return 0;
  }
  for (i = 0; i < p->prog->function_count; i++) {
    const IRFunction *fn = p->prog->functions[i];
    const IRModuleSymbol *symbol;
    if (!fn || !fn->name) {
      continue;
    }
    symbol = rv_module_function(p, fn->name);
    if (!rv_has_body(fn) || rv_map_get(&p->fn_index, fn->name, NULL) ||
        rv_object_skips(p, fn) || (fn->alternative_of && p->object)) {
      continue;
    }
    p->fns[p->fn_count].fn = fn;
    p->fns[p->fn_count].symbol = symbol;
    p->fns[p->fn_count].label = -1;
    if (!rv_map_put(&p->fn_index, fn->name, (int)p->fn_count)) {
      return 0;
    }
    p->fn_count++;
  }
  rv_link_alternatives(p);
  for (i = 0; i < p->prog->module_symbol_count; i++) {
    const IRModuleSymbol *symbol = &p->prog->module_symbols[i];
    if (symbol->kind != IR_MODSYM_VARIABLE || !symbol->name) {
      continue;
    }
    p->globals[p->global_count].symbol = symbol;
    if (!rv_map_put(&p->global_index, symbol->name, (int)p->global_count)) {
      return 0;
    }
    p->global_count++;
  }
  return 1;
}

typedef struct {
  size_t *items;
  size_t count;
} RvWork;

static void rv_mark_name(RvProgram *p, RvWork *work, const char *name);

static void rv_mark_global(RvProgram *p, RvWork *work, RvGlobalInfo *g) {
  size_t i;
  if (g->referenced) {
    return;
  }
  g->referenced = 1;
  rv_mark_name(p, work, g->symbol->init_symbol_ref);
  for (i = 0; i < g->symbol->init_reloc_count; i++) {
    rv_mark_name(p, work, g->symbol->init_relocs[i].symbol);
  }
}

static void rv_mark_name_as(RvProgram *p, RvWork *work, const char *name,
                            int call) {
  int index;
  if (!name || !name[0]) {
    return;
  }
  if (rv_fn_slot_as(p, name, &index, call)) {
    if (!p->fns[index].reachable) {
      p->fns[index].reachable = 1;
      work->items[work->count++] = (size_t)index;
    }
    while (p->fns[index].alt && !p->mir_choosing) {
      index = (int)p->fns[index].alt - 1;
      if (!p->fns[index].reachable) {
        p->fns[index].reachable = 1;
        work->items[work->count++] = (size_t)index;
      }
    }
    return;
  }
  if (rv_map_get(&p->global_index, name, &index)) {
    rv_mark_global(p, work, &p->globals[index]);
  }
}

static void rv_mark_name(RvProgram *p, RvWork *work, const char *name) {
  rv_mark_name_as(p, work, name, 1);
}

static void rv_mark_operand(RvProgram *p, RvWork *work, const IROperand *op) {
  if (op->kind == IR_OPERAND_SYMBOL) {
    rv_mark_name_as(p, work, op->name, 0);
  }
}

static void rv_mark_asm_name(RvProgram *p, void *work, const char *name) {
  int cause;
  if (strcmp(name, RV_TRAP_VECTOR) == 0) {
    rv_mark_name(p, (RvWork *)work, "mettle_trap");
    for (cause = 0; cause < 12; cause++) {
      if (rv_trap_cause_handler(cause)) {
        rv_mark_name(p, (RvWork *)work, rv_trap_cause_handler(cause));
      }
    }
    return;
  }
  rv_mark_name(p, (RvWork *)work, name);
}

static void rv_scan_function(RvProgram *p, RvWork *work, const IRFunction *fn) {
  size_t i;
  size_t k;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_CALL) {
      rv_mark_name(p, work, in->text);
    }
    if (in->op == IR_OP_INLINE_ASM) {
      (void)rv_mark_asm_names(p, in->text, rv_mark_asm_name, work);
    }
    rv_mark_operand(p, work, &in->dest);
    rv_mark_operand(p, work, &in->lhs);
    rv_mark_operand(p, work, &in->rhs);
    for (k = 0; k < in->argument_count; k++) {
      rv_mark_operand(p, work, &in->arguments[k]);
    }
  }
}

static int rv_reach(RvProgram *p, const char *entry) {
  RvWork work;
  size_t next = 0;
  work.items = calloc(p->fn_count + 1, sizeof(*work.items));
  work.count = 0;
  if (!work.items) {
    return 0;
  }
  rv_mark_name(p, &work, entry);
  while (next < work.count) {
    rv_scan_function(p, &work, p->fns[work.items[next++]].fn);
  }
  free(work.items);
  return 1;
}

static const char *rv_entry_name(const RvProgram *p) {
  if (rv_find_fn(p, "_start")) {
    return "_start";
  }
  return rv_find_fn(p, "main") ? "main" : NULL;
}

int rv_reach_again(RvProgram *p) {
  unsigned char *was = calloc(p->global_count + 1, 1);
  const char *entry = rv_entry_name(p);
  size_t i;
  int ok;
  if (!was || !entry) {
    free(was);
    return 0;
  }
  for (i = 0; i < p->fn_count; i++) {
    p->fns[i].reachable = 0;
  }
  for (i = 0; i < p->global_count; i++) {
    was[i] = (unsigned char)p->globals[i].referenced;
    p->globals[i].referenced = 0;
  }
  p->mir_choosing = 1;
  ok = rv_reach(p, entry);
  p->mir_choosing = 0;
  for (i = 0; i < p->global_count; i++) {
    p->globals[i].referenced |= was[i];
  }
  free(was);
  return ok;
}

void rv_reach_mark(RvProgram *p, void *work, const char *name) {
  rv_mark_asm_name(p, work, name);
}

int rv_reach_code(RvProgram *p,
                  int (*scan)(RvProgram *p, size_t index, void *work)) {
  unsigned char *was = calloc(p->global_count + 1, 1);
  const char *entry = rv_entry_name(p);
  RvWork work;
  size_t next = 0;
  size_t i;
  work.items = calloc(p->fn_count + 1, sizeof(*work.items));
  work.count = 0;
  if (!was || !entry || !work.items) {
    free(was);
    free(work.items);
    return 0;
  }
  for (i = 0; i < p->fn_count; i++) {
    p->fns[i].reachable = 0;
  }
  for (i = 0; i < p->global_count; i++) {
    was[i] = (unsigned char)p->globals[i].referenced;
    p->globals[i].referenced = 0;
  }
  p->mir_choosing = 1;
  rv_mark_name(p, &work, entry);
  for (i = 0; i < p->global_count; i++) {
    if (was[i]) {
      rv_mark_global(p, &work, &p->globals[i]);
    }
  }
  while (next < work.count) {
    size_t index = work.items[next++];
    if (!scan(p, index, &work)) {
      rv_scan_function(p, &work, p->fns[index].fn);
    }
  }
  p->mir_choosing = 0;
  for (i = 0; i < p->global_count; i++) {
    p->globals[i].referenced |= was[i];
  }
  free(was);
  free(work.items);
  return 1;
}

static size_t rv_asm_alignment(const IRFunction *fn) {
  size_t best = 0;
  size_t i;
  for (i = 0; fn && i < fn->instruction_count; i++) {
    const char *at = fn->instructions[i].op == IR_OP_INLINE_ASM
                         ? fn->instructions[i].text
                         : NULL;
    while (at && (at = strstr(at, ".balign")) != NULL) {
      unsigned long n;
      at += 7;
      n = strtoul(at, NULL, 0);
      if (n > best) {
        best = n;
      }
    }
  }
  return best;
}

static int rv_lower_aligned(RvProgram *p, const RvFnInfo *entry,
                            const RvFnInfo *start, unsigned char *done) {
  for (;;) {
    size_t best = 4;
    size_t pick = p->fn_count;
    size_t i;
    for (i = 0; i < p->fn_count; i++) {
      size_t a;
      if (!p->fns[i].reachable || done[i] || &p->fns[i] == entry ||
          &p->fns[i] == start) {
        continue;
      }
      a = rv_asm_alignment(p->fns[i].fn);
      if (a > best) {
        best = a;
        pick = i;
      }
    }
    if (pick == p->fn_count) {
      return 1;
    }
    done[pick] = 1;
    if (!rv_lower_function(p, &p->fns[pick])) {
      return 0;
    }
  }
}

static int rv_lower_all(RvProgram *p, RvFnInfo *entry) {
  unsigned char *done;
  size_t i;
  for (i = 0; i < p->fn_count; i++) {
    if (p->fns[i].reachable) {
      p->fns[i].label = riscv_new_label(p->e);
      if (p->fns[i].label < 0) {
        return 0;
      }
    }
  }
  RvFnInfo *start = riscv_image_crash() ? rv_find_fn(p, "mettle_bare_start")
                                         : NULL;
  if (start == entry || (start && !start->reachable)) {
    start = NULL;
  }
  done = calloc(p->fn_count + 1, 1);
  if (!done || !rv_vector_handlers_check(p) || !rv_mir_prepare(p) ||
      !rv_lower_function(p, entry) ||
      (start && !rv_lower_function(p, start)) ||
      !rv_lower_aligned(p, entry, start, done)) {
    free(done);
    return 0;
  }
  for (i = 0; i < p->fn_count; i++) {
    if (p->fns[i].reachable && &p->fns[i] != entry && &p->fns[i] != start &&
        !done[i] && !rv_lower_function(p, &p->fns[i])) {
      free(done);
      return 0;
    }
  }
  free(done);
  if (!rv_emit_trap_vectors(p)) {
    return 0;
  }
  p->functions_end = p->e->item_count;
  rv_mir_release(p);
  return rv_emit_routines(p) && rv_emit_block_routines(p) &&
         rv_handler_free_scan(p) && rv_object_mark(p) &&
         riscv_emit_finalize(p->e);
}

static const char *rv_fn_link_name(const RvFnInfo *info) {
  return info->symbol ? rv_link_name(info->symbol) : info->fn->name;
}

static int rv_define_functions(RvProgram *p, size_t text, size_t base) {
  size_t i;
  if (p->vector_label >= 0 &&
      !binary_emitter_define_symbol(
          p->emitter, RV_TRAP_VECTORS, BINARY_SYMBOL_GLOBAL, text,
          base + riscv_label_offset(p->e, p->vector_label), 0)) {
    return 0;
  }
  for (i = 0; i < p->fn_count; i++) {
    const RvFnInfo *info = &p->fns[i];
    if (info->label < 0) {
      continue;
    }
    if (!binary_emitter_define_symbol(
            p->emitter, rv_fn_link_name(info), BINARY_SYMBOL_GLOBAL, text,
            base + riscv_label_offset(p->e, info->label), 0)) {
      return 0;
    }
  }
  return 1;
}

static int rv_make_sections(RvProgram *p, size_t *text) {
  *text = binary_emitter_get_or_create_section(p->emitter, ".text",
                                               BINARY_SECTION_TEXT, 0, 4);
  p->rodata = binary_emitter_get_or_create_section(
      p->emitter, ".rodata", BINARY_SECTION_RDATA, 0, 8);
  p->data = binary_emitter_get_or_create_section(p->emitter, ".data",
                                                 BINARY_SECTION_DATA, 0, 8);
  p->bss = binary_emitter_get_or_create_section(p->emitter, ".bss",
                                                BINARY_SECTION_BSS, 0, 8);
  return *text != (size_t)-1 && p->rodata != (size_t)-1 &&
         p->data != (size_t)-1 && p->bss != (size_t)-1;
}

static int rv_code_aligns(const RiscvEmit *e) {
  size_t i;
  for (i = 0; i < e->item_count; i++) {
    if (e->items[i].kind == RISCV_ITEM_ALIGN && e->items[i].alignment > 4) {
      return 1;
    }
  }
  return 0;
}

static void rv_image_regions(const BinaryEmitter *emitter, int *data,
                             int *bss) {
  size_t i;
  *data = 0;
  *bss = 0;
  for (i = 0; i < emitter->section_count; i++) {
    const BinarySection *section = &emitter->sections[i];
    int used = section->size > 0 || section->virtual_size > 0;
    if (section->kind == BINARY_SECTION_TEXT ||
        section->kind == BINARY_SECTION_RDATA ||
        section->kind == BINARY_SECTION_DEBUG) {
      continue;
    }
    if (section->kind == BINARY_SECTION_BSS) {
      *bss |= used;
    } else {
      *data |= used;
    }
  }
}

static int rv_regions_kept(const RvProgram *p) {
  int data;
  int bss;
  rv_image_regions(p->emitter, &data, &bss);
  return !(data && p->e->no_data) && !(bss && p->e->no_bss);
}

static int rv_emit_program(RvProgram *p, const char *path,
                           const FlatLayout *layout, char *error,
                           size_t error_capacity) {
  const char *entry = rv_entry_name(p);
  RvFnInfo *info;
  FlatLayout sized;
  RvImageContext image;
  size_t text = 0;
  size_t base = 0;
  int has_data = 0;
  int has_bss = 0;
  if (!entry) {
    return rv_error(error, error_capacity,
                    "the program defines neither _start nor main");
  }
  info = rv_find_fn(p, entry);
  if (!rv_routines_check(p, error, error_capacity) ||
      !rv_block_routines_check(p, error, error_capacity)) {
    return 0;
  }
  if (!rv_reach(p, entry) || !rv_make_sections(p, &text)) {
    return rv_error(error, error_capacity, "out of memory");
  }
  if (!rv_emit_globals(p, error, error_capacity)) {
    return 0;
  }
  riscv_emit_set_origin(p->e, flat_layout_code_base(layout));
  rv_image_regions(p->emitter, &has_data, &has_bss);
  p->e->no_data = !has_data;
  p->e->no_bss = !has_bss;
  riscv_profile_reset_notes();
  if (!rv_lower_all(p, info)) {
    return rv_error(error, error_capacity, "%s", riscv_error_reason(p->e));
  }
  if (!rm_verify_image(p->e, mtlc_target_riscv_extensions())) {
    return rv_error(error, error_capacity, "%s", rm_verify_reason());
  }
  if (!rv_profile_write_map(p)) {
    return rv_error(error, error_capacity, "cannot write the profile map '%s'",
                    riscv_profile_map_path());
  }
  if (!riscv_emit_to_section(p->e, p->emitter, text, &base)) {
    return rv_error(error, error_capacity, "%s", riscv_error_reason(p->e));
  }
  if (base != 0 && rv_code_aligns(p->e)) {
    return rv_error(error, error_capacity,
                    "an asm block asks for alignment, and the code does not "
                    "start its section");
  }
  if (!rv_define_functions(p, text, base) ||
      !(rv_define_routines(p, text, base) &&
        rv_define_block_routines(p, text, base))) {
    return rv_error(error, error_capacity, "%s",
                    binary_emitter_get_error(p->emitter));
  }
  if (riscv_image_crash() && !rv_crash_table(p, text, base)) {
    return rv_error(error, error_capacity,
                    "out of memory writing the crash report table");
  }
  riscv_explain_code(p);
  riscv_annotate_code(p);
  sized = *layout;
  image.p = p;
  image.text = text;
  image.base = base;
  if (riscv_image_elf()) {
    sized.sink = rv_image_sink;
    sized.sink_context = &image;
  }
  if (!riscv_stack_analyze(p, text, base, &sized, error, error_capacity)) {
    return 0;
  }
  if (!rv_regions_kept(p)) {
    return rv_error(error, error_capacity,
                    "the image gained initialised or zeroed data after its "
                    "start-up was laid out without the copy or the clear");
  }
  return binary_emitter_write_flat_layout(p->emitter, path, &sized,
                                          rv_fn_link_name(info), error,
                                          error_capacity);
}

static int rv_reach_roots(RvProgram *p) {
  RvWork work;
  size_t next = 0;
  work.items = calloc(p->fn_count + 1, sizeof(*work.items));
  work.count = 0;
  if (!work.items) {
    return 0;
  }
  rv_object_roots(p, rv_mark_asm_name, &work);
  while (next < work.count) {
    rv_scan_function(p, &work, p->fns[work.items[next++]].fn);
  }
  free(work.items);
  return 1;
}

static RvFnInfo *rv_first_reachable(RvProgram *p) {
  size_t i;
  for (i = 0; i < p->fn_count; i++) {
    if (p->fns[i].reachable) {
      return &p->fns[i];
    }
  }
  return NULL;
}

static size_t rv_code_alignment(const RiscvEmit *e) {
  size_t alignment = 4;
  size_t i;
  for (i = 0; i < e->item_count; i++) {
    if (e->items[i].kind == RISCV_ITEM_ALIGN &&
        e->items[i].alignment > alignment) {
      alignment = e->items[i].alignment;
    }
  }
  return alignment;
}

static int rv_emit_object(RvProgram *p, const char *path, char *error,
                          size_t error_capacity) {
  RvFnInfo *first;
  BinarySection *section;
  size_t text = 0;
  size_t base = 0;
  if (!rv_routines_check(p, error, error_capacity) ||
      !rv_block_routines_check(p, error, error_capacity)) {
    return 0;
  }
  if (!rv_reach_roots(p) || !rv_make_sections(p, &text)) {
    return rv_error(error, error_capacity, "out of memory");
  }
  if (!rv_emit_globals(p, error, error_capacity)) {
    return 0;
  }
  first = rv_first_reachable(p);
  if (first ? !rv_lower_all(p, first)
            : !(rv_emit_routines(p) && rv_emit_block_routines(p) &&
                rv_object_mark(p) && riscv_emit_finalize(p->e))) {
    return rv_error(error, error_capacity, "%s", riscv_error_reason(p->e));
  }
  if (!rm_verify_image(p->e, mtlc_target_riscv_extensions())) {
    return rv_error(error, error_capacity, "%s", rm_verify_reason());
  }
  section = binary_emitter_get_section(p->emitter, text);
  if (section && section->alignment < rv_code_alignment(p->e)) {
    section->alignment = rv_code_alignment(p->e);
  }
  if (!riscv_emit_to_section(p->e, p->emitter, text, &base)) {
    return rv_error(error, error_capacity, "%s", riscv_error_reason(p->e));
  }
  if (base != 0) {
    return rv_error(error, error_capacity,
                    "the code does not start its section");
  }
  if (!rv_define_functions(p, text, base) ||
      !(rv_define_routines(p, text, base) &&
        rv_define_block_routines(p, text, base))) {
    return rv_error(error, error_capacity, "%s",
                    binary_emitter_get_error(p->emitter));
  }
  if (riscv_image_crash() && !rv_crash_table(p, text, base)) {
    return rv_error(error, error_capacity,
                    "out of memory writing the crash report table");
  }
  riscv_explain_code(p);
  riscv_annotate_code(p);
  if (riscv_image_stack_map()) {
    FlatLayout map;
    memset(&map, 0, sizeof(map));
    map.stack_map = riscv_image_stack_map();
    if (!riscv_stack_analyze(p, text, base, &map, error, error_capacity)) {
      return 0;
    }
  }
  if (!rv_object_finish(p, text, path, error, error_capacity)) {
    return 0;
  }
  return !p->keep_lines || rv_image_keep(p, text) ||
         rv_error(error, error_capacity,
                  "out of memory keeping the line information");
}

static int rv_env_level(const char *name) {
  const char *value = getenv(name);
  if (!value || !value[0]) {
    return 0;
  }
  return value[0] >= '0' && value[0] <= '9' ? atoi(value) : 1;
}

int riscv_ir_write_flat(const IRProgram *prog, const char *path,
                        uint64_t image_base, int xlen, char *error,
                        size_t error_capacity) {
  FlatLayout layout;
  memset(&layout, 0, sizeof(layout));
  layout.load_base = image_base;
  return riscv_ir_write_flat_layout(prog, path, &layout, xlen, error,
                                    error_capacity);
}

static int rv_write(const IRProgram *prog, const char *path,
                    const FlatLayout *layout,
                    const RiscvObjectRequest *object, int xlen, char *error,
                    size_t error_capacity) {
  RvProgram p;
  RiscvEmit e;
  int ok;
  int k;
  if (!prog || !path || !path[0] || (!layout && !object)) {
    return rv_error(error, error_capacity, "no program, output path or layout");
  }
  if (xlen != 64 && xlen != 32) {
    return rv_error(error, error_capacity, "RV%d is not a RISC-V width", xlen);
  }
  memset(&p, 0, sizeof(p));
  p.vector_label = -1;
  p.prog = prog;
  p.object = object;
  p.xlen = xlen;
  p.word = xlen / 8;
  p.abi = riscv_abi_isa(xlen, mtlc_target_riscv_extensions());
  p.e = &e;
  p.udiv.label = -1;
  p.sdiv.label = -1;
  p.copy.label = -1;
  p.fill.label = -1;
  p.move.label = -1;
  p.keep_fill.label = -1;
  p.keep_copy.label = -1;
  for (k = 0; k < RV_SOFT_COUNT; k++) {
    p.soft[k].label = -1;
  }
  p.no_homes = rv_homes_disabled() || p.abi->e_base;
  p.mir_baseline = rv_env_level("METTLE_RISCV_BASELINE") != 0;
  p.mir_report = rv_env_level("METTLE_RISCV_REPORT");
  p.mir_check = rv_env_level("METTLE_RISCV_CHECK") != 0;
  p.lower = rv_split(&p) ? rv_pair_lowering() : rv_word_lowering_table();
  p.addr_reloc = p.word == 8 ? BINARY_RELOCATION_ADDR64
                             : BINARY_RELOCATION_ADDR32NB;
  riscv_emit_init(&e, xlen);
  riscv_emit_set_extensions(&e, mtlc_target_riscv_extensions());
  p.keep_lines = (riscv_image_lines() && (object || riscv_image_elf())) ||
                 rv_facts_kept();
  e.lines_on = p.keep_lines || riscv_image_crash();
  p.debug_frames = p.keep_lines && riscv_image_lines() && !rm_release();
  p.debug_locals = p.keep_lines && riscv_image_lines() && !p.debug_frames;
  if (p.debug_frames) {
    p.no_homes = 1;
    p.mir_baseline = 1;
  }
  p.emitter = binary_emitter_create(p.word == 8
                                        ? BINARY_TARGET_FORMAT_ELF_RISCV64
                                        : BINARY_TARGET_FORMAT_ELF_RISCV32);
  rm_set_e(p.abi->e_base);
  rm_set_soft(rv_soft_level(&p));
  riscv_set_float_in_x((mtlc_target_riscv_extensions() & RISCV_EXT_ZFINX) !=
                       0);
  if (rm_verify_on()) {
    p.mir_check = 1;
    rm_verify_begin(&p);
  }
  if (!p.emitter || !p.abi || !rv_compact_checks(prog) ||
      !rv_index_program(&p) || !rv_param_alignments(&p)) {
    ok = rv_error(error, error_capacity, "out of memory");
  } else if (object) {
    ok = rv_emit_object(&p, path, error, error_capacity);
  } else {
    ok = rv_emit_program(&p, path, layout, error, error_capacity);
  }
  rm_set_e(0);
  rm_set_soft(0);
  riscv_set_float_in_x(0);
  rm_verify_end();
  riscv_emit_free(&e);
  if (p.emitter) {
    binary_emitter_destroy(p.emitter);
  }
  rv_map_free(&p.fn_index);
  rv_map_free(&p.global_index);
  for (k = 0; p.fns && k < (int)p.fn_count; k++) {
    free(p.fns[k].debug_names);
    free(p.fns[k].debug_offsets);
    free(p.fns[k].param_align);
  }
  free(p.fns);
  free(p.globals);
  free(p.debug_defs);
  return ok;
}

int riscv_ir_write_flat_layout(const IRProgram *prog, const char *path,
                               const FlatLayout *layout, int xlen, char *error,
                               size_t error_capacity) {
  if (!layout) {
    return rv_error(error, error_capacity, "no program, output path or layout");
  }
  return rv_write(prog, path, layout, NULL, xlen, error, error_capacity);
}

int riscv_ir_write_object(const IRProgram *prog, const char *path, int xlen,
                          const RiscvObjectRequest *request, char *error,
                          size_t error_capacity) {
  if (!request) {
    return rv_error(error, error_capacity, "no object request");
  }
  return rv_write(prog, path, NULL, request, xlen, error, error_capacity);
}
