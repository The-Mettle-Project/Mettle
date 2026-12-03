#include "codegen/binary/riscv_image.h"
#include "codegen/binary/riscv_dwarf_types.h"

#include "common.h"
#include "runtime/owned.h"

#include <stdlib.h>
#include <string.h>

static RvImageDebug *g_image_pending;

static uint64_t rv_image_text(const FlatImage *image, size_t text) {
  size_t k;
  for (k = 0; k < image->count; k++) {
    if (image->places[k].section_index == text) {
      return image->places[k].address;
    }
  }
  return 0;
}

static const RvImageSymbol *rv_image_function_at(const RvImageSymbol *symbols,
                                                 size_t count,
                                                 uint64_t address) {
  size_t k;
  for (k = 0; k < count; k++) {
    if (symbols[k].function && symbols[k].address == address) {
      return &symbols[k];
    }
  }
  return NULL;
}

static int rv_image_by_start(const void *a, const void *b) {
  const RvDwarfFunction *x = (const RvDwarfFunction *)a;
  const RvDwarfFunction *y = (const RvDwarfFunction *)b;
  if (x->start != y->start) {
    return x->start < y->start ? -1 : 1;
  }
  return 0;
}

static int rv_image_by_address(const void *a, const void *b) {
  const RvDwarfRow *x = (const RvDwarfRow *)a;
  const RvDwarfRow *y = (const RvDwarfRow *)b;
  if (x->address != y->address) {
    return x->address < y->address ? -1 : 1;
  }
  return 0;
}

static int rv_image_functions(const RvImageContext *c, uint64_t code,
                              const RvImageSymbol *symbols, size_t count,
                              RvImageDebug *d) {
  const RvProgram *p = c->p;
  size_t i;
  d->functions = calloc(p->fn_count + 1, sizeof(*d->functions));
  if (!d->functions) {
    return 0;
  }
  for (i = 0; i < p->fn_count; i++) {
    const RvFnInfo *info = &p->fns[i];
    RvDwarfFunction *f = &d->functions[d->function_count];
    const RvImageSymbol *symbol;
    if (info->label < 0 || !info->fn) {
      continue;
    }
    f->start = code + riscv_label_offset(p->e, info->label);
    symbol = rv_image_function_at(symbols, count, f->start);
    if (!symbol || symbol->size == 0) {
      continue;
    }
    f->end = f->start + symbol->size;
    f->name = symbol->name;
    f->linkage = symbol->link;
    f->file = info->fn->location.filename;
    f->line = info->fn->location.line;
    if (!rv_image_frame_steps(c, info, code, f) ||
        !rv_image_variables(p, info, d, f) ||
        !rv_image_inlines(p, info, code, f) ||
        !rv_image_inline_variables(p, info, d, f)) {
      rv_image_inlines_free(f);
      return 0;
    }
    d->function_count++;
  }
  qsort(d->functions, d->function_count, sizeof(*d->functions),
        rv_image_by_start);
  return 1;
}

static int rv_image_rows(const RiscvEmit *e, uint64_t code, RvImageDebug *d) {
  size_t k;
  d->rows = calloc(e->line_count + 1, sizeof(*d->rows));
  if (!d->rows) {
    return 0;
  }
  for (k = 0; k < e->line_count; k++) {
    const RiscvLine *line = &e->lines[k];
    uint64_t at = code + (line->item < e->item_count
                              ? e->items[line->item].offset
                              : e->code_size);
    RvDwarfRow *row = &d->rows[d->row_count];
    if (d->row_count && d->rows[d->row_count - 1].address >= at) {
      row = &d->rows[d->row_count - 1];
      if (row->address > at) {
        continue;
      }
    } else {
      d->row_count++;
    }
    row->address = at;
    row->file = line->file;
    row->line = line->line;
    row->column = line->column;
  }
  return 1;
}

void rv_image_debug_free(RvImageDebug *d) {
  size_t k;
  if (!d) {
    return;
  }
  for (k = 0; d->owned && k < d->function_count; k++) {
    free((char *)d->functions[k].name);
    free((char *)d->functions[k].linkage);
  }
  for (k = 0; k < d->function_count; k++) {
    free((void *)d->functions[k].steps);
    rv_image_inlines_free(&d->functions[k]);
  }
  for (k = 0; d->owned && k < d->file_count; k++) {
    free(d->files[k]);
  }
  rv_dwarf_types_free(&d->types);
  free(d->type_keys);
  free(d->files);
  free(d->functions);
  free(d->rows);
  free(d);
}

static int rv_image_collect(const RvImageContext *c, uint64_t code,
                            const RvImageSymbol *symbols, size_t count,
                            RvImageDebug *d) {
  if (mettle_getcwd(d->directory, (int)sizeof(d->directory)) != 0) {
    strcpy(d->directory, ".");
  }
  int ok = rv_image_functions(c, code, symbols, count, d) &&
           rv_image_globals(c->p, symbols, count, d) &&
           rv_image_rows(c->p->e, code, d);
  free(d->type_keys);
  d->type_keys = NULL;
  return ok;
}

int rv_image_build(const RvImageDebug *d, int xlen, RvDwarfOutput *out) {
  RvDwarfInput in;
  memset(&in, 0, sizeof(in));
  in.xlen = xlen;
  in.directory = d->directory;
  in.producer = "mettle";
  in.functions = d->functions;
  in.function_count = d->function_count;
  in.rows = d->rows;
  in.row_count = d->row_count;
  in.types = &d->types;
  return rv_dwarf_build(&in, out);
}

int rv_image_dwarf(const RvImageContext *c, const FlatImage *image,
                   const RvImageSymbol *symbols, size_t count,
                   RvDwarfOutput *out) {
  RvImageDebug *d = calloc(1, sizeof(*d));
  int ok = d && rv_image_collect(c, rv_image_text(image, c->text) + c->base,
                                 symbols, count, d) &&
           rv_image_build(d, c->p->xlen, out);
  rv_image_debug_free(d);
  return ok;
}

static const char *rv_image_own_file(RvImageDebug *d, const char *file) {
  size_t k;
  char **grown;
  if (!file) {
    return NULL;
  }
  for (k = 0; k < d->file_count; k++) {
    if (strcmp(d->files[k], file) == 0) {
      return d->files[k];
    }
  }
  grown = realloc(d->files, (d->file_count + 1) * sizeof(*grown));
  if (!grown) {
    return NULL;
  }
  d->files = grown;
  d->files[d->file_count] = mettle_strdup(file);
  return d->files[d->file_count] ? d->files[d->file_count++] : NULL;
}

static int rv_image_own(RvImageDebug *d) {
  size_t k;
  int ok = 1;
  d->owned = 1;
  for (k = 0; k < d->function_count; k++) {
    RvDwarfFunction *f = &d->functions[k];
    const char *name = f->name;
    const char *linkage = f->linkage;
    f->name = mettle_strdup(name);
    f->linkage = mettle_strdup(linkage);
    f->file = rv_image_own_file(d, f->file);
    ok = ok && f->name && f->linkage;
  }
  for (k = 0; ok && k < d->row_count; k++) {
    d->rows[k].file = rv_image_own_file(d, d->rows[k].file);
  }
  return ok;
}

RvImageDebug *rv_image_gather(RvProgram *p, size_t text) {
  RvImageContext c;
  FlatPlacement *places;
  FlatImage image;
  RvImageSymbol *symbols = NULL;
  size_t count = 0;
  size_t k;
  int ok;
  RvImageDebug *d = calloc(1, sizeof(*d));
  places = calloc(p->emitter->section_count + 1, sizeof(*places));
  memset(&image, 0, sizeof(image));
  for (k = 0; places && k < p->emitter->section_count; k++) {
    places[k].section_index = k;
    places[k].stored = 1;
  }
  image.places = places;
  image.count = places ? p->emitter->section_count : 0;
  c.p = p;
  c.text = text;
  c.base = 0;
  ok = d && places &&
       rv_image_symbols(p, p->emitter, &image, &symbols, &count) &&
       rv_image_collect(&c, 0, symbols, count, d) && rv_image_own(d);
  rv_image_symbols_free(symbols, count);
  free(places);
  if (!ok) {
    rv_image_debug_free(d);
    return NULL;
  }
  return d;
}

int rv_image_keep(RvProgram *p, size_t text) {
  rv_image_debug_free(g_image_pending);
  g_image_pending = rv_image_gather(p, text);
  return g_image_pending != NULL;
}

RvImageDebug *rv_image_take_pending(void) {
  RvImageDebug *d = g_image_pending;
  g_image_pending = NULL;
  return d;
}

static void rv_image_shift(RvImageDebug *d, size_t k, uint64_t to,
                           RvDwarfRow *rows, size_t *row_count) {
  RvDwarfFunction *f = &d->functions[k];
  uint64_t from = f->start;
  size_t r;
  size_t s;
  for (r = 0; r < d->row_count; r++) {
    if (d->rows[r].address >= from && d->rows[r].address < f->end) {
      rows[*row_count] = d->rows[r];
      rows[(*row_count)++].address = d->rows[r].address - from + to;
    }
  }
  for (s = 0; s < f->step_count; s++) {
    ((RvDwarfStep *)f->steps)[s].at = f->steps[s].at - from + to;
  }
  rv_image_inlines_shift(f, from, to);
  f->end = f->end - from + to;
  f->start = to;
}

int rv_image_rebase(RvImageDebug *d, const uint64_t *starts,
                    const int *found) {
  RvDwarfRow *rows = calloc(d->row_count + 1, sizeof(*rows));
  size_t row_count = 0;
  size_t kept = 0;
  size_t k;
  if (!rows) {
    return 0;
  }
  for (k = 0; k < d->function_count; k++) {
    if (!found[k]) {
      free((char *)d->functions[k].name);
      free((char *)d->functions[k].linkage);
      free((void *)d->functions[k].steps);
      rv_image_inlines_free(&d->functions[k]);
      continue;
    }
    rv_image_shift(d, k, starts[k], rows, &row_count);
    d->functions[kept++] = d->functions[k];
  }
  d->function_count = kept;
  free(d->rows);
  d->rows = rows;
  d->row_count = row_count;
  qsort(d->functions, d->function_count, sizeof(*d->functions),
        rv_image_by_start);
  qsort(d->rows, d->row_count, sizeof(*d->rows), rv_image_by_address);
  return 1;
}
