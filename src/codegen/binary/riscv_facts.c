#include "codegen/binary/riscv_facts.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static RvFact *g_facts;
static size_t g_fact_count;
static size_t g_fact_cap;
static int g_facts_on;
static int g_facts_muted;
static const char *g_scope_fn;
static int g_scope_group = -1;

void rv_facts_scope(const char *fn, int group) {
  g_scope_fn = fn;
  g_scope_group = group;
}

void rv_facts_keep(int on) { g_facts_on = on; }

int rv_facts_kept(void) { return g_facts_on; }

void rv_facts_mute(int on) { g_facts_muted = on; }

int rv_facts_muted(void) { return g_facts_muted; }

int rv_fact_wanted(int report) {
  return report || (g_facts_on && !g_facts_muted);
}

static char *rv_fact_dup(const char *text) {
  char *copy;
  size_t n;
  if (!text) {
    return NULL;
  }
  n = strlen(text) + 1;
  copy = malloc(n);
  if (copy) {
    memcpy(copy, text, n);
  }
  return copy;
}

static char *rv_fact_format(const char *format, va_list args) {
  va_list again;
  char *line;
  int n;
  va_copy(again, args);
  n = vsnprintf(NULL, 0, format, again);
  va_end(again);
  if (n < 0) {
    return NULL;
  }
  line = malloc((size_t)n + 1);
  if (line) {
    vsnprintf(line, (size_t)n + 1, format, args);
  }
  return line;
}

static void rv_fact_store(RvFactKind kind, const char *fn, const char *text,
                          const long long *values, int count, char *line) {
  RvFact *f;
  if (g_fact_count == g_fact_cap) {
    size_t cap = g_fact_cap ? g_fact_cap * 2 : 256;
    RvFact *grown = realloc(g_facts, cap * sizeof(*grown));
    if (!grown) {
      free(line);
      return;
    }
    g_facts = grown;
    g_fact_cap = cap;
  }
  f = &g_facts[g_fact_count++];
  memset(f, 0, sizeof(*f));
  f->kind = kind;
  f->group = fn ? -1 : g_scope_group;
  f->fn = rv_fact_dup(fn ? fn : g_scope_fn);
  f->text = rv_fact_dup(text);
  f->line = line;
  f->count = count > RV_FACT_VALUES ? RV_FACT_VALUES : count;
  if (values && f->count > 0) {
    memcpy(f->v, values, (size_t)f->count * sizeof(*values));
  }
}

void rv_fact(int report, RvFactKind kind, const char *fn, const char *text,
             const long long *values, int count, const char *format, ...) {
  char *line = NULL;
  int keep = g_facts_on && !g_facts_muted;
  if (!report && !keep) {
    return;
  }
  if (format) {
    va_list args;
    va_start(args, format);
    line = rv_fact_format(format, args);
    va_end(args);
  }
  if (report && line) {
    fputs(line, stderr);
  }
  if (keep && !fn && kind >= RV_FACT_TRADE && !g_scope_fn) {
    keep = 0;
  }
  if (keep) {
    rv_fact_store(kind, fn, text, values, count, line);
  } else {
    free(line);
  }
}

size_t rv_fact_count(void) { return g_fact_count; }

const RvFact *rv_fact_at(size_t i) {
  return i < g_fact_count ? &g_facts[i] : NULL;
}

const RvFact *rv_fact_find(RvFactKind kind, const char *fn) {
  size_t i = g_fact_count;
  while (i-- > 0) {
    const RvFact *f = &g_facts[i];
    if (f->kind == kind &&
        (!fn || (f->fn && strcmp(f->fn, fn) == 0))) {
      return f;
    }
  }
  return NULL;
}

void rv_facts_clear(void) {
  size_t i;
  for (i = 0; i < g_fact_count; i++) {
    free(g_facts[i].fn);
    free(g_facts[i].text);
    free(g_facts[i].line);
  }
  free(g_facts);
  g_facts = NULL;
  g_fact_count = 0;
  g_fact_cap = 0;
}

static int rv_fact_scoped(RvFactKind kind) {
  return kind == RV_FACT_TRADE || kind == RV_FACT_DID ||
         kind == RV_FACT_DECLINED;
}

void rv_facts_drop(const char *fn) {
  size_t kept = 0;
  size_t i;
  for (i = 0; i < g_fact_count; i++) {
    RvFact *f = &g_facts[i];
    if (fn && f->fn && f->group >= 0 && rv_fact_scoped(f->kind) &&
        strcmp(f->fn, fn) == 0) {
      free(f->fn);
      free(f->text);
      free(f->line);
      continue;
    }
    g_facts[kept++] = *f;
  }
  g_fact_count = kept;
}

int rv_fact_group_live(const RvFact *f, int winner) {
  return f->group < 0 || f->group == winner / 3 || f->group == 100 + winner;
}
