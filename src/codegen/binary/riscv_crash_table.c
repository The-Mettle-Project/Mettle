#include "codegen/binary/riscv_image.h"
#include "common.h"
#include "codegen/target.h"

#include "codegen/binary/riscv_ir.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RV_CRASH_SELF "std/rt/crash_table.mettle"
#define RV_CRASH_NO_FRAME (-1)
#define RV_CRASH_LINE 0
#define RV_CRASH_FILE 1
#define RV_CRASH_FUNC 2
#define RV_CRASH_STEP 3
#define RV_CRASH_INTERRUPT 1
#define RV_CRASH_RUNTIME 2
#define RV_CRASH_MAIN 4

typedef struct {
  uint64_t at;
  int order;
  int op;
  int64_t arg;
  int64_t extra;
} RvCrashEvent;

typedef struct {
  RvCrashEvent *events;
  size_t count;
  size_t room;
  RiscvElfBuffer strings;
  int ok;
} RvCrashTable;

static void rv_crash_event(RvCrashTable *t, uint64_t at, int op, int64_t arg,
                           int64_t extra) {
  RvCrashEvent *e;
  static const int order[4] = {3, 1, 0, 2};
  if (!t->ok) {
    return;
  }
  if (t->count == t->room) {
    size_t room = t->room ? t->room * 2 : 64;
    RvCrashEvent *grown = realloc(t->events, room * sizeof(*grown));
    if (!grown) {
      t->ok = 0;
      return;
    }
    t->events = grown;
    t->room = room;
  }
  e = &t->events[t->count++];
  e->at = at;
  e->order = order[op];
  e->op = op;
  e->arg = arg;
  e->extra = extra;
}

static int64_t rv_crash_string(RvCrashTable *t, const char *text) {
  size_t n = strlen(text) + 1;
  size_t k = 0;
  while (k < t->strings.size) {
    const char *s = (const char *)t->strings.data + k;
    if (strcmp(s, text) == 0) {
      return (int64_t)k;
    }
    k += strlen(s) + 1;
  }
  if (!riscv_elf_buffer_put(&t->strings, text, n)) {
    t->ok = 0;
    return 0;
  }
  return (int64_t)k;
}

static int rv_crash_runtime(const RvDwarfFunction *f) {
  if (f->file && mtlc_target()->freestanding && mettle_path_find(f->file, "/std/")) {
    return 1;
  }
  return f->file &&
         (mettle_path_find(f->file, "std/rt/") ||
          mettle_path_find(f->file, "std/board/"));
}

static int rv_crash_self(const RvDwarfFunction *f) {
  size_t n = f->file ? strlen(f->file) : 0;
  size_t m = strlen(RV_CRASH_SELF);
  return n >= m && strcmp(f->file + n - m, RV_CRASH_SELF) == 0;
}

static const RvDwarfFunction *rv_crash_owner(const RvImageDebug *d,
                                             uint64_t at) {
  size_t k;
  for (k = 0; k < d->function_count; k++) {
    if (at >= d->functions[k].start && at < d->functions[k].end) {
      return &d->functions[k];
    }
  }
  return NULL;
}

static void rv_crash_rows(const RvImageDebug *d, RvCrashTable *t) {
  size_t k;
  const RvDwarfRow *last = NULL;
  const RvDwarfFunction *last_owner = NULL;
  for (k = 0; t->ok && k < d->row_count; k++) {
    const RvDwarfRow *row = &d->rows[k];
    const RvDwarfFunction *owner = rv_crash_owner(d, row->address);
    if (!owner || rv_crash_runtime(owner) || rv_crash_self(owner) ||
        (last && owner == last_owner && last->line == row->line &&
         last->file == row->file)) {
      continue;
    }
    rv_crash_event(t, row->address, RV_CRASH_FILE,
                   rv_crash_string(t, row->file ? row->file : "?"), 0);
    rv_crash_event(t, row->address, RV_CRASH_LINE, (int64_t)row->line, 0);
    last = row;
    last_owner = owner;
  }
}

static int rv_crash_ra_slot(const RvDwarfStep *step, int64_t *slot) {
  int k;
  for (k = 0; k < step->count; k++) {
    if (step->reg[k] == RISCV_RA) {
      *slot = step->slot[k];
      return 1;
    }
  }
  return 0;
}

static void rv_crash_steps(const RvDwarfFunction *f, RvCrashTable *t) {
  int64_t deepest = 0;
  int64_t cfa = 0;
  int64_t slot = 1;
  size_t s;
  for (s = 0; s < f->step_count; s++) {
    const RvDwarfStep *step = &f->steps[s];
    int64_t at_slot = 0;
    int64_t at_cfa = step->cfa;
    int has = rv_crash_ra_slot(step, &at_slot);
    if (step->cfa < deepest) {
      continue;
    }
    deepest = step->cfa;
    if (at_cfa < 0 || at_cfa > 32767 || at_slot < -32768 || at_slot > 0) {
      at_cfa = RV_CRASH_NO_FRAME;
      has = 0;
    }
    if (!has) {
      at_slot = 1;
    }
    if (at_cfa == cfa && at_slot == slot) {
      continue;
    }
    cfa = at_cfa;
    slot = at_slot;
    rv_crash_event(t, step->at, RV_CRASH_STEP, cfa, slot);
  }
}

static void rv_crash_functions(const RvImageDebug *d, RvCrashTable *t,
                               uint64_t *end) {
  size_t k;
  for (k = 0; t->ok && k < d->function_count; k++) {
    const RvDwarfFunction *f = &d->functions[k];
    int runtime = rv_crash_runtime(f) || rv_crash_self(f);
    int64_t name = 0;
    int64_t flags = (f->interrupt ? RV_CRASH_INTERRUPT : 0) |
                    (runtime ? RV_CRASH_RUNTIME : 0) |
                    (f->name && strcmp(f->name, "main") == 0 ? RV_CRASH_MAIN
                                                             : 0);
    if (f->end > *end) {
      *end = f->end;
    }
    if (rv_crash_self(f)) {
      rv_crash_event(t, f->start, RV_CRASH_FUNC, -1, 0);
      continue;
    }
    if (f->name && !runtime) {
      name = rv_crash_string(t, f->name);
    }
    rv_crash_event(t, f->start, RV_CRASH_FUNC, flags | (name << 3), 0);
    rv_crash_steps(f, t);
  }
}

static int rv_crash_compare(const void *a, const void *b) {
  const RvCrashEvent *x = a;
  const RvCrashEvent *y = b;
  if (x->at != y->at) {
    return x->at < y->at ? -1 : 1;
  }
  if (x->order != y->order) {
    return x->order < y->order ? -1 : 1;
  }
  return x < y ? -1 : (x > y ? 1 : 0);
}

static int rv_crash_encode(RvCrashTable *t, RiscvElfBuffer *out) {
  size_t k;
  uint64_t pc = 0;
  int64_t line = 0;
  int64_t file = -1;
  int ok = 1;
  for (k = 0; ok && k < t->count; k++) {
    const RvCrashEvent *e = &t->events[k];
    int64_t arg = e->arg;
    if (e->op == RV_CRASH_FUNC) {
      line = 0;
    } else if (e->op == RV_CRASH_FILE) {
      if (arg == file) {
        continue;
      }
      file = arg;
    } else if (e->op == RV_CRASH_LINE) {
      arg = e->arg - line;
      line = e->arg;
    }
    if ((e->at - pc) & 1) {
      return 0;
    }
    ok = rv_dwarf_sleb(out, (int64_t)((e->at - pc) >> 1)) &&
         rv_dwarf_sleb(out, (int64_t)((uint64_t)arg * 4) | e->op) &&
         (e->op != RV_CRASH_STEP || rv_dwarf_sleb(out, e->extra));
    pc = e->at;
  }
  return ok;
}

static int rv_crash_assemble(RvCrashTable *t, const RvImageDebug *d,
                             RiscvElfBuffer *out, size_t word) {
  RiscvElfBuffer stream;
  uint64_t end = 0;
  size_t head = word + 4;
  int ok;
  memset(&stream, 0, sizeof(stream));
  t->ok = 1;
  rv_crash_string(t, "?");
  rv_crash_functions(d, t, &end);
  rv_crash_rows(d, t);
  rv_crash_event(t, end, RV_CRASH_FUNC, -2, 0);
  ok = t->ok;
  if (ok) {
    qsort(t->events, t->count, sizeof(*t->events), rv_crash_compare);
    ok = rv_crash_encode(t, &stream);
  }
  ok = ok && rv_dwarf_word(out, 0, word) &&
       rv_dwarf_word(out, (uint32_t)(head + stream.size), 4) &&
       riscv_elf_buffer_put(out, stream.data, stream.size) &&
       riscv_elf_buffer_put(out, t->strings.data, t->strings.size);
  riscv_elf_buffer_free(&stream);
  return ok;
}

static int rv_crash_place(RvProgram *p, const RiscvElfBuffer *out, size_t text,
                          size_t base) {
  size_t offset = 0;
  return binary_emitter_define_symbol(p->emitter, ".Lrv.crash.text",
                                      BINARY_SYMBOL_LOCAL, text, base, 0) &&
         binary_emitter_align_section(p->emitter, p->rodata, (size_t)p->word,
                                      0) &&
         binary_emitter_append_bytes(p->emitter, p->rodata, out->data,
                                     out->size, &offset) &&
         binary_emitter_define_symbol(p->emitter, "mettle_crash_table",
                                      BINARY_SYMBOL_GLOBAL, p->rodata, offset,
                                      out->size) &&
         binary_emitter_add_relocation(p->emitter, p->rodata, offset,
                                       p->addr_reloc, ".Lrv.crash.text", 0);
}

static int rv_crash_map_write(const RvImageDebug *d, const char *path) {
  FILE *f = fopen(path, "w");
  size_t k;
  int ok;
  if (!f) {
    return 0;
  }
  fprintf(f, "mettle-crash-map 1\n");
  for (k = 0; k < d->function_count; k++) {
    const RvDwarfFunction *fn = &d->functions[k];
    fprintf(f, "f %llx %llx %d %s %s\n", (unsigned long long)fn->start,
            (unsigned long long)fn->end,
            rv_crash_runtime(fn) || rv_crash_self(fn),
            fn->name ? fn->name : "?", fn->file ? fn->file : "?");
  }
  for (k = 0; k < d->row_count; k++) {
    fprintf(f, "l %llx %d %s\n", (unsigned long long)d->rows[k].address,
            (int)d->rows[k].line, d->rows[k].file ? d->rows[k].file : "?");
  }
  ok = !ferror(f);
  return fclose(f) == 0 && ok;
}

static int rv_crash_bounds(RvProgram *p, const RvImageDebug *d, size_t text,
                           size_t base) {
  uint64_t end = 0;
  size_t k;
  for (k = 0; k < d->function_count; k++) {
    if (d->functions[k].end > end) {
      end = d->functions[k].end;
    }
  }
  unsigned char size[4];
  size_t offset = 0;
  for (k = 0; k < 4; k++) {
    size[k] = (unsigned char)(end >> (8 * k));
  }
  return binary_emitter_define_symbol(p->emitter, "mettle_crash_text",
                                      BINARY_SYMBOL_GLOBAL, text, base, 0) &&
         binary_emitter_align_section(p->emitter, p->rodata, 4, 0) &&
         binary_emitter_append_bytes(p->emitter, p->rodata, size, 4,
                                     &offset) &&
         binary_emitter_define_symbol(p->emitter, "mettle_crash_text_size",
                                      BINARY_SYMBOL_GLOBAL, p->rodata, offset,
                                      4) &&
         (!riscv_image_crash_map() ||
          rv_crash_map_write(d, riscv_image_crash_map()));
}

int rv_crash_table(RvProgram *p, size_t text, size_t base) {
  RvImageDebug *d = rv_image_gather(p, text);
  if (d && !riscv_image_crash_table()) {
    int bounded = rv_crash_bounds(p, d, text, base);
    rv_image_debug_free(d);
    return bounded;
  }
  RvCrashTable t;
  RiscvElfBuffer out;
  int ok;
  memset(&t, 0, sizeof(t));
  memset(&out, 0, sizeof(out));
  ok = d && rv_crash_assemble(&t, d, &out, (size_t)p->word) &&
       rv_crash_place(p, &out, text, base);
  riscv_elf_buffer_free(&out);
  riscv_elf_buffer_free(&t.strings);
  free(t.events);
  rv_image_debug_free(d);
  return ok;
}
