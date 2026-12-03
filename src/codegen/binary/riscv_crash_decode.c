#include "codegen/binary/riscv_ir.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RV_DECODE_TEXT 256
#define RV_DECODE_WORDS 16

typedef struct {
  unsigned long long start;
  unsigned long long end;
  int runtime;
  char name[RV_DECODE_TEXT];
  char file[RV_DECODE_TEXT];
} RvDecodeFunction;

typedef struct {
  unsigned long long at;
  int line;
  char file[RV_DECODE_TEXT];
} RvDecodeRow;

typedef struct {
  RvDecodeFunction *functions;
  size_t function_count;
  RvDecodeRow *rows;
  size_t row_count;
} RvDecodeMap;

static int rv_decode_grow(void **items, size_t count, size_t size) {
  void *grown;
  if (count & (count - 1)) {
    return 1;
  }
  grown = realloc(*items, (count ? count * 2 : 64) * size);
  if (!grown) {
    return 0;
  }
  *items = grown;
  return 1;
}

static int rv_decode_line(RvDecodeMap *m, const char *line) {
  RvDecodeFunction f;
  RvDecodeRow r;
  if (sscanf(line, "f %llx %llx %d %255s %255s", &f.start, &f.end,
             &f.runtime, f.name, f.file) == 5) {
    if (!rv_decode_grow((void **)&m->functions, m->function_count,
                        sizeof(f))) {
      return 0;
    }
    m->functions[m->function_count++] = f;
  } else if (sscanf(line, "l %llx %d %255s", &r.at, &r.line, r.file) == 3) {
    if (!rv_decode_grow((void **)&m->rows, m->row_count, sizeof(r))) {
      return 0;
    }
    m->rows[m->row_count++] = r;
  }
  return 1;
}

static int rv_decode_load(RvDecodeMap *m, const char *image) {
  char path[4096];
  char line[1024];
  FILE *f;
  int ok = 1;
  snprintf(path, sizeof(path), "%s.crash", image);
  f = fopen(path, "r");
  if (!f) {
    fprintf(stderr,
            "Error: no crash map '%s'; build the image with "
            "--crash-report=addresses and --emit-flat %s\n",
            path, image);
    return 0;
  }
  if (!fgets(line, sizeof(line), f) ||
      strncmp(line, "mettle-crash-map 1", 18) != 0) {
    fprintf(stderr, "Error: '%s' is not a crash map\n", path);
    fclose(f);
    return 0;
  }
  while (ok && fgets(line, sizeof(line), f)) {
    ok = rv_decode_line(m, line);
  }
  fclose(f);
  return ok;
}

static const RvDecodeFunction *rv_decode_owner(const RvDecodeMap *m,
                                               unsigned long long at) {
  size_t k;
  for (k = 0; k < m->function_count; k++) {
    if (at >= m->functions[k].start && at < m->functions[k].end) {
      return &m->functions[k];
    }
  }
  return NULL;
}

static const RvDecodeRow *rv_decode_row(const RvDecodeMap *m,
                                        const RvDecodeFunction *f,
                                        unsigned long long at) {
  const RvDecodeRow *best = NULL;
  size_t k;
  for (k = 0; k < m->row_count; k++) {
    const RvDecodeRow *r = &m->rows[k];
    if (r->at <= at && r->at >= f->start && (!best || r->at >= best->at)) {
      best = r;
    }
  }
  return best;
}

static void rv_decode_cause(unsigned long long cause, FILE *out) {
  static const char *const named[] = {
      "panic", "Fatal error: null pointer dereference",
      "Fatal error: array index out of bounds", "Fatal error: failed check",
      "Fatal error: integer divide by zero"};
  if (cause >= 0x100 && cause <= 0x104) {
    fprintf(out, "%s\n", named[cause - 0x100]);
  } else {
    fprintf(out, "trap %s%02llx\n", cause & 0x80 ? "irq " : "", cause & 0x7f);
  }
}

static int rv_decode_words(const char *line, unsigned long long *words) {
  const char *at = strchr(line, '!');
  int count = 0;
  char *end;
  if (!at) {
    return 0;
  }
  at++;
  while (count < RV_DECODE_WORDS) {
    while (*at == ' ') {
      at++;
    }
    if (!isxdigit((unsigned char)*at)) {
      break;
    }
    words[count++] = strtoull(at, &end, 16);
    at = end;
  }
  return count;
}

static unsigned long long rv_decode_at(const unsigned long long *words,
                                       int k) {
  return k == 0 ? words[0] : words[k] - 1;
}

static int rv_decode_later(const RvDecodeMap *m,
                           const unsigned long long *words, int count, int k,
                           const RvDecodeFunction *f) {
  return k >= 2 && k + 1 < count &&
         rv_decode_owner(m, rv_decode_at(words, k + 1)) == f;
}

static void rv_decode_frames(const RvDecodeMap *m,
                             const unsigned long long *words, int count,
                             FILE *out) {
  const RvDecodeFunction *last = NULL;
  int frame = 0;
  int k;
  for (k = 0; k < count; k++) {
    unsigned long long at = rv_decode_at(words, k);
    const RvDecodeFunction *f = rv_decode_owner(m, at);
    const RvDecodeRow *r = f ? rv_decode_row(m, f, at) : NULL;
    if (k == 1 || !f || !r || f->runtime || (k > 0 && f == last) ||
        rv_decode_later(m, words, count, k, f)) {
      continue;
    }
    if (frame == 0) {
      fprintf(out, "  --> %s:%d in %s\nStack trace:\n", r->file, r->line,
              f->name);
    }
    fprintf(out, "  #%d %s at %s:%d (0x%llX)\n", frame++, f->name, r->file,
            r->line, k == 0 ? words[0] : words[k]);
    last = f;
  }
}

static void rv_decode_report(const RvDecodeMap *m,
                             const unsigned long long *words, int count,
                             FILE *out) {
  unsigned long long all[RV_DECODE_WORDS + 1];
  int k;
  rv_decode_cause(words[1], out);
  all[0] = words[0];
  all[1] = 0;
  for (k = 2; k < count; k++) {
    all[k] = words[k];
  }
  rv_decode_frames(m, all, count, out);
}

int riscv_crash_decode(const char *image, FILE *in, FILE *out) {
  RvDecodeMap m;
  char line[1024];
  unsigned long long words[RV_DECODE_WORDS];
  int found = 0;
  memset(&m, 0, sizeof(m));
  if (!rv_decode_load(&m, image)) {
    free(m.functions);
    free(m.rows);
    return 1;
  }
  while (fgets(line, sizeof(line), in)) {
    int count = rv_decode_words(line, words);
    if (count >= 2) {
      rv_decode_report(&m, words, count, out);
      found = 1;
    } else {
      fputs(line, out);
    }
  }
  free(m.functions);
  free(m.rows);
  return found ? 0 : 1;
}
