#include "codegen/binary/riscv_annotate.h"

#include "codegen/binary/riscv_core.h"
#include "codegen/binary/riscv_explain.h"
#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_image.h"
#include "codegen/binary/riscv_mir_objective.h"
#include "common.h"
#include "ir/optimizer/ir_optimize_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  RV_AN_ALU = 0,
  RV_AN_LOAD,
  RV_AN_STORE,
  RV_AN_BRANCH,
  RV_AN_JUMP,
  RV_AN_CALL,
  RV_AN_MUL,
  RV_AN_DIV,
  RV_AN_FLOAT,
  RV_AN_FRAME,
  RV_AN_SYSTEM,
  RV_AN_KINDS
};

static const char *const g_rv_an_kinds[RV_AN_KINDS] = {
    "alu",  "load", "store", "branch", "jump",  "call",
    "mul",  "div",  "float", "frame",  "system"};

typedef struct {
  size_t off;
  int len;
  uint32_t word;
  size_t line;
  int cycles;
  int kind;
  int depth;
  long long target;
  char text[80];
} RvAnInsn;

typedef struct {
  char *name;
  char *file;
  size_t line;
  size_t size;
  int allocated;
  RvAnInsn *insns;
  size_t count;
} RvAnFn;

typedef struct {
  const char *fn;
  size_t first;
  size_t last;
  int depth;
  size_t count;
  long long cycles;
} RvAnLoop;

static struct {
  int enabled;
  const char *output;
  const char *source;
  int lo;
  int hi;
  const char *only;
  int hot;
  int xlen;
  RvAnFn *fns;
  size_t count;
} g_rv_an;

void riscv_annotate_configure(int enabled, const char *output,
                              const char *flat, const char *source, int lo,
                              int hi, const char *only, int hot) {
  g_rv_an.enabled = enabled;
  g_rv_an.output = flat ? flat : output;
  g_rv_an.source = source;
  g_rv_an.lo = lo;
  g_rv_an.hi = hi;
  g_rv_an.only = only;
  g_rv_an.hot = hot;
}

int riscv_annotate_enabled(void) { return g_rv_an.enabled; }

static void rv_an_clear(void) {
  size_t k;
  for (k = 0; k < g_rv_an.count; k++) {
    free(g_rv_an.fns[k].name);
    free(g_rv_an.fns[k].file);
    free(g_rv_an.fns[k].insns);
  }
  free(g_rv_an.fns);
  g_rv_an.fns = NULL;
  g_rv_an.count = 0;
}

static int rv_an_kind(const RiscvInst *x) {
  RiscvFormat format = riscv_op_info(x->op)->format;
  if (format == RISCV_FMT_LOAD || format == RISCV_FMT_FLOAD ||
      format == RISCV_FMT_LR) {
    return RV_AN_LOAD;
  }
  if (format == RISCV_FMT_S || format == RISCV_FMT_FSTORE ||
      format == RISCV_FMT_AMO) {
    return RV_AN_STORE;
  }
  if (format == RISCV_FMT_B) {
    return RV_AN_BRANCH;
  }
  if (format == RISCV_FMT_STACK || format == RISCV_FMT_SPAIR) {
    return RV_AN_FRAME;
  }
  if (format == RISCV_FMT_CSR || format == RISCV_FMT_CSR_IMM ||
      format == RISCV_FMT_FIXED) {
    return RV_AN_SYSTEM;
  }
  if (format >= RISCV_FMT_FR && format <= RISCV_FMT_FUNARYN) {
    return RV_AN_FLOAT;
  }
  if (x->op == RISCV_OP_JAL || x->op == RISCV_OP_JALR) {
    return x->rd == RISCV_RA ? RV_AN_CALL : RV_AN_JUMP;
  }
  if ((x->op >= RISCV_OP_DIV && x->op <= RISCV_OP_REMU) ||
      (x->op >= RISCV_OP_DIVW && x->op <= RISCV_OP_REMUW)) {
    return RV_AN_DIV;
  }
  if (x->op == RISCV_OP_MUL || x->op == RISCV_OP_MULW ||
      (x->op >= RISCV_OP_MULH && x->op <= RISCV_OP_MULHU)) {
    return RV_AN_MUL;
  }
  return RV_AN_ALU;
}

static uint32_t rv_an_word(const RiscvEmit *e, size_t at) {
  uint32_t word = 0;
  int k;
  for (k = 0; k < 4; k++) {
    if (at + (size_t)k < e->code_size) {
      word |= (uint32_t)e->code[at + (size_t)k] << (8 * k);
    }
  }
  return word;
}

static size_t rv_an_line_at(const RiscvEmit *e, const char *file, size_t at) {
  size_t best = 0;
  size_t best_at = 0;
  size_t k;
  for (k = 0; k < e->line_count; k++) {
    const RiscvLine *l = &e->lines[k];
    size_t where = l->item < e->item_count ? e->items[l->item].offset
                                           : e->code_size;
    if (where <= at && where >= best_at && l->line &&
        strcmp(l->file ? l->file : "", file ? file : "") == 0) {
      best = l->line;
      best_at = where;
    }
  }
  return best;
}

static void rv_an_decode(const RiscvIsa *isa, const RiscvEmit *e,
                         RvAnInsn *in) {
  RiscvInst x;
  int ok;
  in->word = rv_an_word(e, in->off);
  in->len = riscv_instruction_length(in->word & 0xFFFFu) == 2 ? 2 : 4;
  if (in->len == 2) {
    in->word &= 0xFFFFu;
  }
  ok = in->len == 2 ? riscv_decode16(isa, (uint16_t)in->word, &x)
                    : riscv_decode(isa->xlen, in->word, &x);
  if (riscv_format_word(isa, in->word, in->text, sizeof(in->text)) < 0) {
    snprintf(in->text, sizeof(in->text),
             in->len == 2 ? ".half 0x%04x" : ".word 0x%08x",
             (unsigned)in->word);
  }
  in->cycles = ok ? riscv_explain_op_cost(&x, isa->xlen)
                  : (int)rm_core_cost(RISCV_COST_BASE);
  in->kind = ok ? rv_an_kind(&x) : RV_AN_ALU;
  in->target = -1;
  if (ok && (riscv_op_info(x.op)->format == RISCV_FMT_B ||
             (x.op == RISCV_OP_JAL && x.rd == 0)) &&
      x.imm < 0) {
    in->target = (long long)in->off + x.imm;
  }
}

static void rv_an_depths(RvAnFn *f) {
  size_t i;
  size_t k;
  for (i = 0; i < f->count; i++) {
    const RvAnInsn *edge = &f->insns[i];
    if (edge->target < 0) {
      continue;
    }
    for (k = 0; k < f->count; k++) {
      if ((long long)f->insns[k].off >= edge->target &&
          f->insns[k].off <= edge->off) {
        f->insns[k].depth++;
      }
    }
  }
}

static void rv_an_reloc(const RiscvEmit *e, RvAnInsn *in) {
  size_t k;
  for (k = 0; k < e->reloc_count; k++) {
    if (e->relocs[k].offset == in->off && e->relocs[k].symbol) {
      size_t used = strlen(in->text);
      snprintf(in->text + used, sizeof(in->text) - used, "  <%s>",
               e->relocs[k].symbol);
      return;
    }
  }
}

static int rv_an_capture(const RvProgram *p, const RvFnInfo *info,
                         size_t start, size_t size, RvAnFn *f) {
  RiscvIsa isa;
  size_t at = start;
  const RvFact *lower = rv_fact_find(RV_FACT_LOWER, info->fn->name);
  f->insns = calloc(size / 2 + 1, sizeof(*f->insns));
  f->name = mettle_strdup(info->fn->name);
  f->file = mettle_strdup(info->fn->location.filename);
  if (!f->insns || !f->name || !f->file) {
    return 0;
  }
  f->line = info->fn->location.line;
  f->size = size;
  f->allocated = lower && lower->count > 0 && lower->v[0] == 1;
  isa.xlen = p->xlen;
  isa.extensions = riscv_emit_extensions(p->e);
  while (at < start + size && at < p->e->code_size) {
    RvAnInsn *in = &f->insns[f->count++];
    in->off = at;
    rv_an_decode(&isa, p->e, in);
    rv_an_reloc(p->e, in);
    in->line = rv_an_line_at(p->e, info->fn->location.filename, at);
    in->off = at - start;
    if (in->target >= 0) {
      in->target -= (long long)start;
    }
    at += (size_t)in->len;
  }
  rv_an_depths(f);
  return 1;
}

static const RvImageSymbol *rv_an_symbol(const RvImageSymbol *symbols,
                                         size_t count, uint64_t address) {
  size_t k;
  for (k = 0; k < count; k++) {
    if (symbols[k].function && symbols[k].address == address &&
        symbols[k].size) {
      return &symbols[k];
    }
  }
  return NULL;
}

static int rv_an_function(const RvProgram *p, const RvFnInfo *info,
                          const RvImageSymbol *symbols, size_t count) {
  size_t start = riscv_label_offset(p->e, info->label);
  const RvImageSymbol *symbol = rv_an_symbol(symbols, count, start);
  RvAnFn *grown;
  if (!symbol || !ir_explain_file_enabled(info->fn->location.filename) ||
      (g_rv_an.only && strcmp(g_rv_an.only, info->fn->name) != 0)) {
    return 1;
  }
  grown = realloc(g_rv_an.fns, (g_rv_an.count + 1) * sizeof(*grown));
  if (!grown) {
    return 0;
  }
  g_rv_an.fns = grown;
  memset(&grown[g_rv_an.count], 0, sizeof(*grown));
  return rv_an_capture(p, info, start, (size_t)symbol->size,
                       &grown[g_rv_an.count++]);
}

void riscv_annotate_code(const RvProgram *p) {
  FlatPlacement *places;
  FlatImage image;
  RvImageSymbol *symbols = NULL;
  size_t count = 0;
  size_t k;
  if (!g_rv_an.enabled) {
    return;
  }
  rv_an_clear();
  g_rv_an.xlen = p->xlen;
  places = calloc(p->emitter->section_count + 1, sizeof(*places));
  memset(&image, 0, sizeof(image));
  for (k = 0; places && k < p->emitter->section_count; k++) {
    places[k].section_index = k;
    places[k].stored = 1;
  }
  image.places = places;
  image.count = places ? p->emitter->section_count : 0;
  if (places && rv_image_symbols(p, p->emitter, &image, &symbols, &count)) {
    for (k = 0; k < p->fn_count; k++) {
      if (p->fns[k].label >= 0 && p->fns[k].fn &&
          !rv_an_function(p, &p->fns[k], symbols, count)) {
        break;
      }
    }
  }
  rv_image_symbols_free(symbols, count);
  free(places);
}

typedef struct {
  char **lines;
  size_t count;
  char *text;
} RvAnSource;

static void rv_an_source_load(RvAnSource *s, const char *path) {
  FILE *in = path ? fopen(path, "rb") : NULL;
  long size;
  char *c;
  memset(s, 0, sizeof(*s));
  if (!in) {
    return;
  }
  fseek(in, 0, SEEK_END);
  size = ftell(in);
  fseek(in, 0, SEEK_SET);
  s->text = size >= 0 ? malloc((size_t)size + 1) : NULL;
  s->lines = s->text ? calloc((size_t)size + 2, sizeof(*s->lines)) : NULL;
  if (!s->lines || fread(s->text, 1, (size_t)size, in) != (size_t)size) {
    fclose(in);
    free(s->text);
    free(s->lines);
    memset(s, 0, sizeof(*s));
    return;
  }
  fclose(in);
  s->text[size] = '\0';
  s->lines[s->count++] = s->text;
  for (c = s->text; *c; c++) {
    if (*c == '\n') {
      *c = '\0';
      s->lines[s->count++] = c + 1;
    }
  }
}

static const char *rv_an_source_line(const RvAnSource *s, size_t line) {
  return line > 0 && line <= s->count ? s->lines[line - 1] : "";
}

static const char *rv_an_base(const char *path) {
  const char *base = path ? path : "";
  const char *c;
  for (c = base; *c; c++) {
    if (*c == '/' || *c == '\\') {
      base = c + 1;
    }
  }
  return base;
}

static const char *rv_an_core(void) {
  static const char *const names[RISCV_CORE_COUNT] = RISCV_CORE_NAMES;
  int core = rm_core();
  return core >= 0 && core < RISCV_CORE_COUNT ? names[core] : "generic";
}

static int rv_an_wanted(size_t line) {
  return g_rv_an.lo == 0 ||
         ((int)line >= g_rv_an.lo && (int)line <= g_rv_an.hi);
}

static long long rv_an_total(const RvAnFn *f) {
  long long total = 0;
  size_t k;
  for (k = 0; k < f->count; k++) {
    total += f->insns[k].cycles;
  }
  return total;
}

static void rv_an_bytes(const RvAnInsn *in, char *out, size_t size) {
  if (in->len == 2) {
    snprintf(out, size, "%02x %02x", (unsigned)(in->word & 0xFFu),
             (unsigned)((in->word >> 8) & 0xFFu));
  } else {
    snprintf(out, size, "%02x %02x %02x %02x", (unsigned)(in->word & 0xFFu),
             (unsigned)((in->word >> 8) & 0xFFu),
             (unsigned)((in->word >> 16) & 0xFFu),
             (unsigned)((in->word >> 24) & 0xFFu));
  }
}

static long long rv_an_run(const RvAnFn *f, size_t from, size_t *to) {
  long long cycles = 0;
  size_t k = from;
  while (k < f->count && f->insns[k].line == f->insns[from].line) {
    cycles += f->insns[k++].cycles;
  }
  *to = k;
  return cycles;
}

static void rv_an_print_insn(const RvAnInsn *in) {
  char bytes[16];
  rv_an_bytes(in, bytes, sizeof(bytes));
  printf("     %04zx  %-11s  %-32s %2dc%s\n", in->off, bytes, in->text,
         in->cycles, in->depth ? "  loop" : "");
}

static void rv_an_print_mix(const RvAnFn *f) {
  int mix[RV_AN_KINDS];
  size_t k;
  memset(mix, 0, sizeof(mix));
  for (k = 0; k < f->count; k++) {
    mix[f->insns[k].kind]++;
  }
  printf("     mix:");
  for (k = 0; k < RV_AN_KINDS; k++) {
    if (mix[k]) {
      printf(" %s=%d", g_rv_an_kinds[k], mix[k]);
    }
  }
  printf("\n");
}

static size_t rv_an_loops(const RvAnFn *f, RvAnLoop *out, size_t cap) {
  size_t n = 0;
  size_t i;
  for (i = 0; i < f->count && n < cap; i++) {
    const RvAnInsn *edge = &f->insns[i];
    size_t k;
    if (edge->target < 0) {
      continue;
    }
    memset(&out[n], 0, sizeof(out[n]));
    out[n].fn = f->name;
    out[n].depth = edge->depth;
    out[n].first = (size_t)-1;
    for (k = 0; k < f->count; k++) {
      const RvAnInsn *in = &f->insns[k];
      if ((long long)in->off >= edge->target && in->off <= edge->off) {
        out[n].count++;
        out[n].cycles += in->cycles;
        if (in->line && in->line < out[n].first) {
          out[n].first = in->line;
        }
        if (in->line > out[n].last) {
          out[n].last = in->line;
        }
      }
    }
    if (out[n].first == (size_t)-1) {
      out[n].first = 0;
    }
    n++;
  }
  return n;
}

static void rv_an_print_lines(const RvAnFn *f) {
  size_t line;
  size_t top = 0;
  size_t k;
  for (k = 0; k < f->count; k++) {
    top = f->insns[k].line > top ? f->insns[k].line : top;
  }
  printf("  -- cost by source line --\n");
  for (line = 0; line <= top; line++) {
    long long cycles = 0;
    size_t insns = 0;
    size_t bytes = 0;
    for (k = 0; k < f->count; k++) {
      if (f->insns[k].line == line) {
        cycles += f->insns[k].cycles;
        bytes += (size_t)f->insns[k].len;
        insns++;
      }
    }
    if (insns && rv_an_wanted(line)) {
      printf("     line %4zu  %3zu insns  %4zu bytes  %4lld cycles\n", line,
             insns, bytes, cycles);
    }
  }
}

static void rv_an_print_fn(const RvAnFn *f, const RvAnSource *src) {
  RvAnLoop loops[64];
  size_t nloops = rv_an_loops(f, loops, 64);
  size_t k = 0;
  printf("==== %s  (%s:%zu)  %zu bytes  [%s] ====\n", f->name,
         rv_an_base(f->file), f->line, f->size,
         f->allocated ? "register-allocated" : "baseline");
  printf("  -- summary: %zu instructions, ~%lld cycles one pass through, "
         "%zu loop%s --\n",
         f->count, rv_an_total(f), nloops, nloops == 1 ? "" : "s");
  rv_an_print_mix(f);
  for (k = 0; k < nloops; k++) {
    printf("  ; loop @ lines %zu-%zu: %zu instructions, %lld cycles per "
           "iteration\n",
           loops[k].first, loops[k].last, loops[k].count, loops[k].cycles);
  }
  k = 0;
  while (k < f->count) {
    size_t to;
    long long cycles = rv_an_run(f, k, &to);
    if (rv_an_wanted(f->insns[k].line)) {
      printf("  %4zu | %-56s %4lldc\n", f->insns[k].line,
             rv_an_source_line(src, f->insns[k].line), cycles);
      for (; k < to; k++) {
        rv_an_print_insn(&f->insns[k]);
      }
    }
    k = to;
  }
  rv_an_print_lines(f);
  printf("\n");
}

static int rv_an_loop_order(const void *a, const void *b) {
  const RvAnLoop *x = (const RvAnLoop *)a;
  const RvAnLoop *y = (const RvAnLoop *)b;
  if (x->cycles != y->cycles) {
    return x->cycles > y->cycles ? -1 : 1;
  }
  return strcmp(x->fn, y->fn);
}

static int rv_an_fn_order(const void *a, const void *b) {
  long long x = rv_an_total(*(const RvAnFn *const *)a);
  long long y = rv_an_total(*(const RvAnFn *const *)b);
  return x > y ? -1 : x < y;
}

static void rv_an_print_hot(void) {
  RvAnLoop loops[256];
  const RvAnFn *order[256];
  size_t n = 0;
  size_t fns = 0;
  size_t k;
  for (k = 0; k < g_rv_an.count && fns < 256; k++) {
    order[fns++] = &g_rv_an.fns[k];
    n += rv_an_loops(&g_rv_an.fns[k], loops + n, 256 - n);
  }
  qsort(loops, n, sizeof(*loops), rv_an_loop_order);
  qsort(order, fns, sizeof(*order), rv_an_fn_order);
  printf("# codegen hotspots: %s (core %s, static cycles)\n",
         rv_an_base(g_rv_an.source), rv_an_core());
  for (k = 0; k < n && (int)k < g_rv_an.hot; k++) {
    printf("  loop %s lines %zu-%zu: %lld cycles per iteration, %zu "
           "instructions\n",
           loops[k].fn, loops[k].first, loops[k].last, loops[k].cycles,
           loops[k].count);
  }
  for (k = 0; k < fns && (int)k < g_rv_an.hot; k++) {
    printf("  function %s: %lld cycles one pass through, %zu bytes\n",
           order[k]->name, rv_an_total(order[k]), order[k]->size);
  }
  printf("\n");
}

static void rv_an_json_string(FILE *o, const char *text) {
  const char *c;
  fputc('"', o);
  for (c = text ? text : ""; *c; c++) {
    if (*c == '"' || *c == '\\') {
      fprintf(o, "\\%c", *c);
    } else if ((unsigned char)*c < 0x20) {
      fprintf(o, "\\u%04x", (unsigned)(unsigned char)*c);
    } else {
      fputc(*c, o);
    }
  }
  fputc('"', o);
}

static void rv_an_json_insns(FILE *o, const RvAnFn *f) {
  size_t k;
  fputs(",\"insns\":[", o);
  for (k = 0; k < f->count; k++) {
    const RvAnInsn *in = &f->insns[k];
    char bytes[16];
    rv_an_bytes(in, bytes, sizeof(bytes));
    fprintf(o, "%s{\"idx\":%zu,\"off\":%zu,\"len\":%d,\"line\":%zu,"
               "\"bytes\":\"%s\",\"asm\":",
            k ? "," : "", k, in->off, in->len, in->line, bytes);
    rv_an_json_string(o, in->text);
    fprintf(o, ",\"kind\":\"%s\",\"cycles\":%d,\"depth\":%d}",
            g_rv_an_kinds[in->kind], in->cycles, in->depth);
  }
  fputc(']', o);
}

static void rv_an_json_lines(FILE *o, const RvAnFn *f) {
  size_t line;
  size_t top = 0;
  size_t k;
  int first = 1;
  for (k = 0; k < f->count; k++) {
    top = f->insns[k].line > top ? f->insns[k].line : top;
  }
  fputs(",\"lines\":[", o);
  for (line = 0; line <= top; line++) {
    long long cycles = 0;
    size_t insns = 0;
    size_t bytes = 0;
    for (k = 0; k < f->count; k++) {
      if (f->insns[k].line == line) {
        cycles += f->insns[k].cycles;
        bytes += (size_t)f->insns[k].len;
        insns++;
      }
    }
    if (insns) {
      fprintf(o, "%s{\"line\":%zu,\"insns\":%zu,\"bytes\":%zu,"
                 "\"cycles\":%lld}",
              first ? "" : ",", line, insns, bytes, cycles);
      first = 0;
    }
  }
  fputc(']', o);
}

static void rv_an_json_fn(FILE *o, const RvAnFn *f) {
  RvAnLoop loops[64];
  size_t n = rv_an_loops(f, loops, 64);
  int mix[RV_AN_KINDS];
  size_t k;
  int first = 1;
  memset(mix, 0, sizeof(mix));
  for (k = 0; k < f->count; k++) {
    mix[f->insns[k].kind]++;
  }
  fputs("{\"name\":", o);
  rv_an_json_string(o, f->name);
  fputs(",\"file\":", o);
  rv_an_json_string(o, rv_an_base(f->file));
  fprintf(o, ",\"line\":%zu,\"byte_size\":%zu,\"backend\":\"%s\","
             "\"summary\":{\"totalCycles\":%lld,\"insns\":%zu,"
             "\"loops\":%zu,\"mix\":{",
          f->line, f->size, f->allocated ? "register-allocated" : "baseline",
          rv_an_total(f), f->count, n);
  for (k = 0; k < RV_AN_KINDS; k++) {
    if (mix[k]) {
      fprintf(o, "%s\"%s\":%d", first ? "" : ",", g_rv_an_kinds[k], mix[k]);
      first = 0;
    }
  }
  fputs("}},\"loops\":[", o);
  for (k = 0; k < n; k++) {
    fprintf(o, "%s{\"line\":%zu,\"endLine\":%zu,\"depth\":%d,\"insns\":%zu,"
               "\"cycles\":%lld}",
            k ? "," : "", loops[k].first, loops[k].last, loops[k].depth,
            loops[k].count, loops[k].cycles);
  }
  fputc(']', o);
  rv_an_json_lines(o, f);
  rv_an_json_insns(o, f);
  fputc('}', o);
}

static char *rv_an_json_path(void) {
  const char *src = g_rv_an.output ? g_rv_an.output : g_rv_an.source;
  const char *suffix = ".annot.json";
  size_t n;
  size_t dot;
  size_t i;
  char *out;
  if (!src) {
    return mettle_strdup("a.annot.json");
  }
  n = strlen(src);
  dot = n;
  for (i = n; i > 0; i--) {
    if (src[i - 1] == '/' || src[i - 1] == '\\') {
      break;
    }
    if (src[i - 1] == '.') {
      dot = i - 1;
      break;
    }
  }
  out = malloc(dot + strlen(suffix) + 1);
  if (out) {
    memcpy(out, src, dot);
    strcpy(out + dot, suffix);
  }
  return out;
}

static void rv_an_write_json(void) {
  char *path = rv_an_json_path();
  FILE *o = path ? fopen(path, "wb") : NULL;
  size_t k;
  if (!o) {
    fprintf(stderr, "--annotate-asm: could not write '%s'\n",
            path ? path : "?");
    free(path);
    return;
  }
  fputs("{\"version\":3,\"source\":", o);
  rv_an_json_string(o, rv_an_base(g_rv_an.source));
  fprintf(o, ",\"syntax\":\"riscv\",\"target\":\"riscv%d\",\"core\":\"%s\","
             "\"functions\":[",
          g_rv_an.xlen, rv_an_core());
  for (k = 0; k < g_rv_an.count; k++) {
    if (k) {
      fputc(',', o);
    }
    rv_an_json_fn(o, &g_rv_an.fns[k]);
  }
  fputs("]}\n", o);
  fclose(o);
  fprintf(stderr, "--annotate-asm: wrote %s (%zu function%s)\n", path,
          g_rv_an.count, g_rv_an.count == 1 ? "" : "s");
  free(path);
}

static void rv_an_print_query(void) {
  size_t k;
  if (g_rv_an.lo) {
    printf("# codegen query: %s lines %d-%d\n\n", rv_an_base(g_rv_an.source),
           g_rv_an.lo, g_rv_an.hi);
  } else {
    printf("; Mettle codegen annotation  (%s)\n",
           rv_an_base(g_rv_an.source));
    printf("; one row = one emitted instruction: offset in the function, "
           "encoding, instruction, cycles\n");
    printf("; cycles come from the %s core model the estimate uses;\n"
           "; a branch counts as taken, a load as a hit\n\n",
           rv_an_core());
  }
  for (k = 0; k < g_rv_an.count; k++) {
    const RvAnFn *f = &g_rv_an.fns[k];
    RvAnSource src;
    size_t i;
    int any = 0;
    for (i = 0; i < f->count; i++) {
      any = any || rv_an_wanted(f->insns[i].line);
    }
    if (!any) {
      continue;
    }
    rv_an_source_load(&src, f->file);
    rv_an_print_fn(f, &src);
    free(src.text);
    free(src.lines);
  }
}

void riscv_annotate_flush(int ok) {
  if (!g_rv_an.enabled) {
    return;
  }
  if (ok) {
    rv_an_write_json();
    if (g_rv_an.hot) {
      rv_an_print_hot();
    } else {
      rv_an_print_query();
    }
  }
  rv_an_clear();
}
