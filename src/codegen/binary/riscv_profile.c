#include "codegen/binary/riscv_profile.h"
#include "codegen/binary/riscv_ir_internal.h"
#include "common.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  size_t fn;
  int call;
  int key;
  size_t item;
  int flip;
} RpNote;

typedef struct {
  size_t fn;
  int key;
  uint64_t addr;
  int flip;
  int role;
  int factor;
  uint64_t fall;
  uint64_t target;
  uint64_t taken;
} RpSite;

typedef struct {
  uint64_t addr;
  uint64_t taken;
  uint64_t fell;
} RpRaw;

typedef struct {
  uint64_t addr;
  uint64_t count;
} RpRun;

typedef struct {
  uint64_t start;
  uint64_t end;
} RpSpan;

typedef struct {
  RpFunc *fns;
  RpSpan *spans;
  size_t count;
  RpSite *sites;
  size_t site_count;
  RpRaw *raws;
  size_t raw_count;
  RpRun *runs;
  size_t run_count;
} RpMap;

static MTLC_THREAD_LOCAL const char *g_rp_map_out = NULL;
static MTLC_THREAD_LOCAL const char *g_rp_use = NULL;
static MTLC_THREAD_LOCAL const char *g_rp_use_map = NULL;
static MTLC_THREAD_LOCAL int g_rp_loaded = 0;
static MTLC_THREAD_LOCAL RpMap g_rp;
static MTLC_THREAD_LOCAL RpNote *g_rp_notes = NULL;
static MTLC_THREAD_LOCAL size_t g_rp_note_count = 0;
static MTLC_THREAD_LOCAL size_t g_rp_note_cap = 0;

void riscv_profile_set_map(const char *path) { g_rp_map_out = path; }

void riscv_profile_set_use(const char *profile, const char *map) {
  g_rp_use = profile;
  g_rp_use_map = map;
  g_rp_loaded = 0;
}

const char *riscv_profile_map_path(void) { return g_rp_map_out; }

int riscv_profile_wanted(void) { return g_rp_use != NULL; }

void riscv_profile_reset_notes(void) { g_rp_note_count = 0; }

int riscv_profile_note(size_t fn, int call, int key, size_t item, int flip) {
  RpNote *n;
  if (!g_rp_map_out) {
    return 1;
  }
  if (g_rp_note_count == g_rp_note_cap) {
    size_t cap = g_rp_note_cap ? g_rp_note_cap * 2 : 256;
    RpNote *grown = realloc(g_rp_notes, cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    g_rp_notes = grown;
    g_rp_note_cap = cap;
  }
  n = &g_rp_notes[g_rp_note_count++];
  n->fn = fn;
  n->call = call;
  n->key = key;
  n->item = item;
  n->flip = flip;
  return 1;
}

static uint64_t rp_function_end(const RvProgram *p, uint64_t start,
                                 uint64_t end) {
  size_t i;
  for (i = 0; i < p->fn_count; i++) {
    const RvFnInfo *info = &p->fns[i];
    uint64_t at;
    if (info->label < 0) {
      continue;
    }
    at = p->e->origin + riscv_label_offset(p->e, info->label);
    if (at > start && at < end) {
      end = at;
    }
  }
  return end;
}

static void rp_write_branch(FILE *f, const RvProgram *p, const RpNote *n) {
  const RiscvItem *item = &p->e->items[n->item];
  uint64_t at = p->e->origin + item->offset;
  uint64_t fall = 0;
  uint64_t target = 0;
  int flip = n->flip;
  if (item->form >= 2) {
    flip ^= 1;
  } else {
    fall = at + item->size;
    target = p->e->origin + riscv_label_offset(p->e, item->label);
  }
  fprintf(f, "b %d %" PRIx64 " %d %" PRIx64 " %" PRIx64 "\n", n->key, at, flip,
          fall, target);
}

static int rp_note_kind_fits(const RvProgram *p, const RpNote *n) {
  RiscvItemKind kind;
  if (n->item >= p->e->item_count) {
    return 0;
  }
  kind = p->e->items[n->item].kind;
  return n->call ? kind == RISCV_ITEM_CALL || kind == RISCV_ITEM_SYMBOL_CALL ||
                       kind == RISCV_ITEM_INST
                 : kind == RISCV_ITEM_BRANCH;
}

static void rp_write_function(FILE *f, const RvProgram *p, size_t fn) {
  const RvFnInfo *info = &p->fns[fn];
  uint64_t start = p->e->origin + riscv_label_offset(p->e, info->label);
  uint64_t end = rp_function_end(p, start, p->e->origin + p->e->code_size);
  size_t k;
  const char *of = info->fn->alternative_of;
  fprintf(f, "f %s%s %08" PRIx32 " %" PRIx64 " %" PRIx64 " %d\n",
          of ? of : info->fn->name, of ? "~inlined" : "", info->key_hash,
          start, end, info->key_count);
  for (k = 0; k < g_rp_note_count; k++) {
    const RpNote *n = &g_rp_notes[k];
    if (n->fn != fn || !rp_note_kind_fits(p, n)) {
      continue;
    }
    if (n->call) {
      fprintf(f, "c %d %" PRIx64 "\n", n->key,
              p->e->origin + p->e->items[n->item].offset);
    } else {
      rp_write_branch(f, p, n);
    }
  }
}

int rv_profile_write_map(const RvProgram *p) {
  FILE *f;
  size_t i;
  if (!g_rp_map_out) {
    return 1;
  }
  f = fopen(g_rp_map_out, "w");
  if (!f) {
    return 0;
  }
  fprintf(f, "mettle-profile-map 1\n");
  for (i = 0; i < p->fn_count; i++) {
    if (p->fns[i].label >= 0) {
      rp_write_function(f, p, i);
    }
  }
  return fclose(f) == 0;
}

static void rp_free_map(RpMap *m) {
  size_t i;
  for (i = 0; i < m->count; i++) {
    free(m->fns[i].name);
    free(m->fns[i].keys);
  }
  free(m->fns);
  free(m->spans);
  free(m->sites);
  free(m->raws);
  free(m->runs);
  memset(m, 0, sizeof(*m));
}

static int rp_grow(void **items, size_t count, size_t size) {
  void *grown;
  if (count & (count - 1)) {
    return 1;
  }
  grown = realloc(*items, (count ? count * 2 : 16) * size);
  if (!grown) {
    return 0;
  }
  *items = grown;
  return 1;
}

static int rp_add_function(RpMap *m, const char *name, uint32_t hash,
                           RpSpan span, int keys) {
  RpFunc *fn;
  if (!rp_grow((void **)&m->fns, m->count, sizeof(*m->fns)) ||
      !rp_grow((void **)&m->spans, m->count, sizeof(*m->spans))) {
    return 0;
  }
  fn = &m->fns[m->count];
  memset(fn, 0, sizeof(*fn));
  fn->name = malloc(strlen(name) + 1);
  fn->keys = calloc((size_t)keys + 1, sizeof(*fn->keys));
  if (!fn->name || !fn->keys) {
    free(fn->name);
    free(fn->keys);
    return 0;
  }
  memcpy(fn->name, name, strlen(name) + 1);
  fn->hash = hash;
  fn->key_count = keys;
  m->spans[m->count++] = span;
  return 1;
}

static int rp_add_site(RpMap *m, int key, const uint64_t *where, int flip) {
  RpSite *s;
  if (!m->count || key < 1 || key > m->fns[m->count - 1].key_count ||
      !rp_grow((void **)&m->sites, m->site_count, sizeof(*m->sites))) {
    return m->count != 0;
  }
  s = &m->sites[m->site_count++];
  s->fn = m->count - 1;
  s->key = key;
  s->addr = where[0];
  s->fall = where[1];
  s->target = where[2];
  s->flip = flip & 1;
  s->role = (flip >> 1) & 3;
  s->factor = (flip >> 3) + 1;
  s->taken = 0;
  return 1;
}

static int rp_map_line(RpMap *m, const char *line) {
  char name[1024];
  unsigned hash;
  unsigned long long a;
  unsigned long long b;
  unsigned long long c;
  int keys;
  int flip;
  if (sscanf(line, "f %1023s %x %llx %llx %d", name, &hash, &a, &b, &keys) ==
      5) {
    RpSpan span;
    span.start = a;
    span.end = b;
    return keys >= 0 && keys < 65536 &&
           rp_add_function(m, name, (uint32_t)hash, span, keys);
  }
  if (sscanf(line, "b %d %llx %d %llx %llx", &keys, &a, &flip, &b, &c) == 5 &&
      flip >= 0 && flip < 8 * RP_FACTOR_CAP) {
    uint64_t where[3];
    where[0] = a;
    where[1] = b;
    where[2] = c;
    return rp_add_site(m, keys, where, flip);
  }
  return line[0] == 'c' || line[0] == 'm' || line[0] == '\n';
}

static int rp_read_map(RpMap *m, const char *path) {
  char line[1200];
  FILE *f = fopen(path, "r");
  int ok = f != NULL;
  if (!ok) {
    return 0;
  }
  if (!fgets(line, sizeof(line), f) ||
      strncmp(line, "mettle-profile-map 1", 20) != 0) {
    ok = 0;
  }
  while (ok && fgets(line, sizeof(line), f)) {
    ok = rp_map_line(m, line);
  }
  fclose(f);
  return ok;
}

static int rp_compare_sites(const void *a, const void *b) {
  const RpSite *x = (const RpSite *)a;
  const RpSite *y = (const RpSite *)b;
  return x->addr < y->addr ? -1 : x->addr > y->addr;
}

static RpSite *rp_site_at(const RpMap *m, uint64_t addr) {
  RpSite probe;
  probe.addr = addr;
  return (RpSite *)bsearch(&probe, m->sites, m->site_count, sizeof(*m->sites),
                           rp_compare_sites);
}

static RpFunc *rp_function_at(RpMap *m, uint64_t addr, int start_only) {
  size_t i;
  for (i = 0; i < m->count; i++) {
    if (start_only ? m->spans[i].start == addr
                   : addr >= m->spans[i].start && addr < m->spans[i].end) {
      return &m->fns[i];
    }
  }
  return NULL;
}

static uint64_t rp_runs_at(const RpMap *m, uint64_t addr) {
  size_t lo = 0;
  size_t hi = m->run_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (m->runs[mid].addr < addr) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo < m->run_count && m->runs[lo].addr == addr ? m->runs[lo].count
                                                        : 0;
}

static int64_t rp_entries(const RpMap *m, const RpSite *s) {
  uint64_t runs = rp_runs_at(m, s->target);
  uint64_t back = 0;
  size_t k;
  for (k = 0; k < m->site_count; k++) {
    if (m->sites[k].target == s->target && m->sites[k].fn == s->fn) {
      back += m->sites[k].taken;
    }
  }
  return runs > back ? (int64_t)(runs - back) : 0;
}

static void rp_count_branch(RpMap *m, const RpRaw *raw) {
  const RpSite *s = rp_site_at(m, raw->addr);
  RpFunc *fn;
  RpCount *c;
  uint64_t taken;
  int64_t yes;
  int64_t no;
  if (!s) {
    return;
  }
  fn = &m->fns[s->fn];
  if ((s->fall && rp_runs_at(m, s->fall) < raw->fell) ||
      (s->target && rp_runs_at(m, s->target) < raw->taken)) {
    fn->bad = 1;
  }
  c = &fn->keys[s->key];
  taken = raw->taken;
  if (s->factor > 1) {
    taken = (raw->taken + raw->fell) * (uint64_t)s->factor - raw->fell;
  }
  yes = (int64_t)(s->flip ? raw->fell : taken);
  no = (int64_t)(s->flip ? taken : raw->fell);
  c->role_yes[s->role] += yes;
  c->role_no[s->role] += no;
  if (s->role == RP_ROLE_FOLDED && s->target) {
    int64_t entered = rp_entries(m, s);
    yes += s->flip ? 0 : entered;
    no += s->flip ? entered : 0;
  }
  c->yes += yes;
  c->no += no;
}

static int rp_raw_branch(RpMap *m, uint64_t addr, uint64_t taken,
                         uint64_t fell) {
  RpRaw *r;
  if (!rp_grow((void **)&m->raws, m->raw_count, sizeof(*m->raws))) {
    return 0;
  }
  r = &m->raws[m->raw_count++];
  r->addr = addr;
  r->taken = taken;
  r->fell = fell;
  return 1;
}

static int rp_raw_run(RpMap *m, uint64_t addr, uint64_t cycles,
                      uint64_t count) {
  RpFunc *fn = rp_function_at(m, addr, 0);
  if (fn) {
    fn->cycles += (int64_t)cycles;
  }
  if (!rp_grow((void **)&m->runs, m->run_count, sizeof(*m->runs))) {
    return 0;
  }
  m->runs[m->run_count].addr = addr;
  m->runs[m->run_count++].count = count;
  return 1;
}

static int rp_raw_line(RpMap *m, const char *line) {
  unsigned long long a;
  unsigned long long b;
  unsigned long long c;
  RpFunc *fn;
  if (sscanf(line, "b %llx %llu %llu", &a, &b, &c) == 3) {
    return rp_raw_branch(m, a, b, c);
  }
  if (sscanf(line, "c %llx %llu", &a, &b) == 2) {
    fn = rp_function_at(m, a, 1);
    if (fn) {
      fn->calls += (int64_t)b;
    }
    return 1;
  }
  if (sscanf(line, "x %llx %llu %llu", &a, &b, &c) == 3) {
    return rp_raw_run(m, a, b, c);
  }
  return 1;
}

static int rp_compare_runs(const void *a, const void *b) {
  const RpRun *x = (const RpRun *)a;
  const RpRun *y = (const RpRun *)b;
  return x->addr < y->addr ? -1 : x->addr > y->addr;
}

static int rp_read_raw(RpMap *m, const char *path) {
  char line[256];
  FILE *f = fopen(path, "r");
  int ok;
  size_t k;
  if (!f) {
    return 0;
  }
  ok = fgets(line, sizeof(line), f) &&
       strncmp(line, "rvsim-profile 1", 15) == 0;
  while (ok && fgets(line, sizeof(line), f)) {
    ok = rp_raw_line(m, line);
  }
  fclose(f);
  qsort(m->sites, m->site_count, sizeof(*m->sites), rp_compare_sites);
  qsort(m->runs, m->run_count, sizeof(*m->runs), rp_compare_runs);
  for (k = 0; ok && k < m->raw_count; k++) {
    RpSite *site = rp_site_at(m, m->raws[k].addr);
    if (site) {
      site->taken += m->raws[k].taken;
    }
  }
  for (k = 0; ok && k < m->raw_count; k++) {
    rp_count_branch(m, &m->raws[k]);
  }
  return ok;
}

static int rp_load(void) {
  if (g_rp_loaded) {
    return g_rp_loaded > 0;
  }
  g_rp_loaded = -1;
  if (!g_rp_use || !g_rp_use_map) {
    return 0;
  }
  if (!rp_read_map(&g_rp, g_rp_use_map) || !rp_read_raw(&g_rp, g_rp_use)) {
    fprintf(stderr, "Warning: profile '%s' with map '%s' could not be read; "
                    "compiling without it\n",
            g_rp_use, g_rp_use_map);
    rp_free_map(&g_rp);
    return 0;
  }
  g_rp_loaded = 1;
  return 1;
}

const RpFunc *riscv_profile_function(const char *name) {
  size_t i;
  if (!name || !rp_load()) {
    return NULL;
  }
  for (i = 0; i < g_rp.count; i++) {
    if (strcmp(g_rp.fns[i].name, name) == 0) {
      return &g_rp.fns[i];
    }
  }
  return NULL;
}

long long riscv_profile_calls(const char *name) {
  (void)name;
  return -1;
}
