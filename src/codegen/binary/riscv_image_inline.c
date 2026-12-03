#include "codegen/binary/riscv_image.h"

#include "common.h"

#include <stdlib.h>
#include <string.h>

static RvDwarfInline *rv_inl_find(RvDwarfFunction *f, unsigned site) {
  const IRInlineSite *s = ir_inline_site(site);
  RvDwarfInline *grown;
  RvDwarfInline *in;
  size_t k;
  for (k = 0; k < f->inline_count; k++) {
    if (f->inlines[k].site == site) {
      return &f->inlines[k];
    }
  }
  grown = realloc(f->inlines, (f->inline_count + 1) * sizeof(*grown));
  if (!grown || !s) {
    if (grown) {
      f->inlines = grown;
    }
    return NULL;
  }
  f->inlines = grown;
  in = &grown[f->inline_count];
  memset(in, 0, sizeof(*in));
  in->site = site;
  in->parent = (size_t)-1;
  in->callee = mettle_strdup(s->callee);
  in->call_file = s->call.filename ? mettle_strdup(s->call.filename) : NULL;
  in->call_line = s->call.line;
  f->inline_count++;
  return in->callee && (in->call_file || !s->call.filename) ? in : NULL;
}

static int rv_inl_range(RvDwarfInline *in, uint64_t from, uint64_t to) {
  uint64_t *grown;
  if (in->range_count && in->ranges[in->range_count * 2 - 1] == from) {
    in->ranges[in->range_count * 2 - 1] = to;
    return 1;
  }
  grown = realloc(in->ranges, (in->range_count + 1) * 2 * sizeof(*grown));
  if (!grown) {
    return 0;
  }
  in->ranges = grown;
  grown[in->range_count * 2] = from;
  grown[in->range_count * 2 + 1] = to;
  in->range_count++;
  return 1;
}

static int rv_inl_item(RvDwarfFunction *f, unsigned site, uint64_t from,
                       uint64_t to) {
  int hops = 0;
  while (site && hops++ < 64) {
    const IRInlineSite *s = ir_inline_site(site);
    RvDwarfInline *in = rv_inl_find(f, site);
    if (!in || !s || !rv_inl_range(in, from, to)) {
      return 0;
    }
    site = s->parent;
  }
  return 1;
}

static void rv_inl_parents(RvDwarfFunction *f) {
  size_t k;
  size_t j;
  for (k = 0; k < f->inline_count; k++) {
    const IRInlineSite *s = ir_inline_site(f->inlines[k].site);
    for (j = 0; s && j < f->inline_count; j++) {
      if (f->inlines[j].site == s->parent) {
        f->inlines[k].parent = j;
      }
    }
  }
}

int rv_image_inlines(const RvProgram *p, const RvFnInfo *info, uint64_t code,
                     RvDwarfFunction *f) {
  size_t k;
  if (!p->debug_locals || info->label < 0 ||
      info->label >= p->e->label_count) {
    return 1;
  }
  for (k = p->e->label_item[info->label]; k < p->e->item_count; k++) {
    const RiscvItem *it = &p->e->items[k];
    uint64_t at = code + it->offset;
    if (at >= f->end) {
      break;
    }
    if (it->size && it->site &&
        !rv_inl_item(f, it->site, at, at + it->size)) {
      return 0;
    }
  }
  rv_inl_parents(f);
  return 1;
}

void rv_image_inlines_free(RvDwarfFunction *f) {
  size_t k;
  for (k = 0; k < f->inline_count; k++) {
    free(f->inlines[k].callee);
    free(f->inlines[k].call_file);
    free(f->inlines[k].ranges);
  }
  free(f->inlines);
  f->inlines = NULL;
  f->inline_count = 0;
}

void rv_image_inlines_shift(RvDwarfFunction *f, uint64_t from, uint64_t to) {
  size_t k;
  size_t r;
  for (k = 0; k < f->inline_count; k++) {
    for (r = 0; r < f->inlines[k].range_count * 2; r++) {
      f->inlines[k].ranges[r] = f->inlines[k].ranges[r] - from + to;
    }
  }
}
