#include "smt_internal.h"
#include "smt_stamp.h"
#include "runtime/owned.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CACHE_FORMAT 2u

typedef struct {
  uint64_t a;
  uint64_t b;
  uint64_t length;
} Hasher;

typedef struct {
  SmtCacheKey *keys;
  size_t cap;
  size_t count;
  int loaded;
  char path[1024];
} ProofCache;

static ProofCache g_cache;
static int g_cache_use;
static char g_cache_lock;

static void cache_lock(void) {
  while (__atomic_test_and_set(&g_cache_lock, __ATOMIC_ACQUIRE)) {
  }
}

static void cache_unlock(void) { __atomic_clear(&g_cache_lock, __ATOMIC_RELEASE); }

void smt_cache_use(int enabled) { g_cache_use = enabled; }

int smt_cache_active(void) { return g_cache_use; }

static void hash_word(Hasher *h, uint64_t v) {
  h->a = (h->a ^ v) * 0x100000001B3ULL;
  h->a ^= h->a >> 29;
  h->b += v * 0x9E3779B97F4A7C15ULL;
  h->b = (h->b ^ (h->b >> 31)) * 0xBF58476D1CE4E5B9ULL;
  h->length++;
}

static void hash_text(Hasher *h, const char *text) {
  uint64_t n = 0, word = 0;
  for (const char *p = text; *p; p++, n++) {
    word = (word << 8) | (unsigned char)*p;
    if ((n & 7u) == 7u) {
      hash_word(h, word);
      word = 0;
    }
  }
  hash_word(h, word);
  hash_word(h, n);
}

static void hash_solver_build(Hasher *h) {
  static const char *const stamps[] = {
      smt_stamp_term,      smt_stamp_bits,     smt_stamp_blast,
      smt_stamp_sat,       smt_stamp_drup,     smt_stamp_solver,
      smt_stamp_normalize, smt_stamp_interval, smt_stamp_layout,
      smt_stamp_fp};
  for (size_t i = 0; i < sizeof(stamps) / sizeof(stamps[0]); i++) {
    hash_text(h, stamps[i]);
  }
  hash_text(h, __DATE__ " " __TIME__);
}

static void hash_sort(Hasher *h, const SmtCtx *ctx, SmtSort sort) {
  const SmtSortInfo *s = &ctx->sorts[sort];
  hash_word(h, ((uint64_t)s->kind << 32) | s->width);
  if (s->kind == SMT_SORT_ARRAY) {
    hash_sort(h, ctx, s->a);
    hash_sort(h, ctx, s->b);
  }
}

static void hash_node(Hasher *h, const SmtCtx *ctx, SmtTerm t,
                      const uint32_t *canon) {
  const SmtNode *n = &ctx->nodes[t];
  hash_word(h, ((uint64_t)n->kind << 32) | n->nargs);
  hash_sort(h, ctx, n->sort);
  if (n->kind == SMT_K_CONST) {
    for (unsigned i = 0; i < SMT_WORDS; i++) {
      hash_word(h, ctx->consts[n->p0].w[i]);
    }
  } else if (n->kind == SMT_K_VAR) {
    hash_text(h, ctx->names[n->p0]);
  } else if (n->kind == SMT_K_APPLY) {
    const SmtFuncInfo *fn = &ctx->funcs[n->p0];
    hash_text(h, ctx->names[fn->name]);
    hash_sort(h, ctx, fn->range);
    for (uint32_t k = 0; k < fn->arity; k++) {
      hash_sort(h, ctx, ctx->func_domains[fn->domain + k]);
    }
  } else {
    hash_word(h, ((uint64_t)n->p0 << 32) | n->p1);
  }
  for (unsigned i = 0; i < n->nargs; i++) {
    hash_word(h, canon[smt_arg(ctx, t, i)]);
  }
}

int smt_cache_key(SmtCtx *ctx, SmtTerm root, SmtCacheKey *key) {
  uint32_t *canon = calloc(ctx->node_count, sizeof(uint32_t));
  uint32_t *stack = malloc(64u * sizeof(uint32_t));
  if (!canon || !stack) {
    free(canon);
    free(stack);
    return 0;
  }
  size_t depth = 0, cap = 64u;
  uint32_t next = 0;
  Hasher h = {0xCBF29CE484222325ULL ^ CACHE_FORMAT,
              0x2545F4914F6CDD1DULL + SMT_K_COUNT, 0};
  hash_solver_build(&h);
  stack[depth++] = root;
  while (depth) {
    SmtTerm t = stack[depth - 1u];
    if (canon[t]) {
      depth--;
      continue;
    }
    int ready = 1;
    for (unsigned i = ctx->nodes[t].nargs; i-- > 0;) {
      SmtTerm c = smt_arg(ctx, t, i);
      if (!canon[c]) {
        if (depth == cap) {
          cap *= 2u;
          stack = realloc(stack, cap * sizeof(uint32_t));
        }
        stack[depth++] = c;
        ready = 0;
      }
    }
    if (!ready) {
      continue;
    }
    depth--;
    hash_node(&h, ctx, t, canon);
    canon[t] = ++next;
  }
  free(stack);
  free(canon);
  key->a = h.a;
  key->b = h.b;
  key->length = h.length;
  return 1;
}

static size_t cache_slot(const ProofCache *c, const SmtCacheKey *key) {
  size_t slot = (size_t)(key->a ^ (key->b >> 17)) & (c->cap - 1u);
  while (c->keys[slot].length &&
         (c->keys[slot].a != key->a || c->keys[slot].b != key->b ||
          c->keys[slot].length != key->length)) {
    slot = (slot + 1u) & (c->cap - 1u);
  }
  return slot;
}

static void cache_insert(ProofCache *c, const SmtCacheKey *key) {
  if ((c->count + 1u) * 2u > c->cap) {
    ProofCache grown = *c;
    grown.cap = c->cap ? c->cap * 2u : 4096u;
    grown.keys = calloc(grown.cap, sizeof(SmtCacheKey));
    if (!grown.keys) {
      return;
    }
    for (size_t i = 0; i < c->cap; i++) {
      if (c->keys[i].length) {
        grown.keys[cache_slot(&grown, &c->keys[i])] = c->keys[i];
      }
    }
    free(c->keys);
    c->keys = grown.keys;
    c->cap = grown.cap;
  }
  size_t slot = cache_slot(c, key);
  if (!c->keys[slot].length) {
    c->keys[slot] = *key;
    c->count++;
  }
}

static uint64_t record_check(const SmtCacheKey *key) {
  return (key->a * 0xD6E8FEB86659FD93ULL) ^ (key->b + key->length) ^
         0x5EED00000000CAFEULL;
}

static void make_dirs(char *path) {
  for (char *at = path; *at; at++) {
    if ((*at == '/' || *at == '\\') && at > path && at[-1] != ':') {
      char saved = *at;
      *at = '\0';
      mettle_make_directory(path);
      *at = saved;
    }
  }
}

static int cache_path(char *out, size_t cap) {
  const char *explicit_path = getenv("METTLE_PROOF_CACHE");
  if (explicit_path && explicit_path[0]) {
    if (strcmp(explicit_path, "0") == 0) {
      return 0;
    }
    snprintf(out, cap, "%s", explicit_path);
    return 1;
  }
  const char *base = getenv("METTLE_CACHE");
  const char *tail = "";
  if (!base || !base[0]) {
    base = getenv("LOCALAPPDATA");
    tail = "/Mettle/cache";
  }
  if (!base || !base[0]) {
    base = getenv("XDG_CACHE_HOME");
    tail = "/mettle";
  }
  if (!base || !base[0]) {
    base = getenv("HOME");
    tail = "/.cache/mettle";
  }
  if (!base || !base[0]) {
    return 0;
  }
  snprintf(out, cap, "%s%s/proofs.bin", base, tail);
  return 1;
}

static void cache_load(ProofCache *c) {
  c->loaded = 1;
  if (!cache_path(c->path, sizeof(c->path))) {
    c->path[0] = '\0';
    return;
  }
  make_dirs(c->path);
  FILE *f = fopen(c->path, "rb");
  if (!f) {
    return;
  }
  uint64_t rec[4];
  while (fread(rec, sizeof(rec), 1, f) == 1) {
    SmtCacheKey key = {rec[0], rec[1], rec[2]};
    if (key.length && rec[3] == record_check(&key)) {
      cache_insert(c, &key);
    }
  }
  fclose(f);
}

void smt_cache_undecided_key(const SmtCacheKey *key, uint64_t conflicts,
                              uint64_t propagations, SmtCacheKey *out) {
  Hasher h = {key->a, key->b, 0};
  hash_word(&h, conflicts);
  hash_word(&h, propagations);
  out->a = h.a;
  out->b = h.b;
  out->length = key->length | (1ULL << 63);
}

static int cache_known_locked(const SmtCacheKey *key) {
  if (!g_cache.loaded) {
    cache_load(&g_cache);
  }
  return g_cache.cap && g_cache.keys[cache_slot(&g_cache, key)].length != 0;
}

int smt_cache_known(const SmtCacheKey *key) {
  if (!g_cache_use) {
    return 0;
  }
  cache_lock();
  int known = cache_known_locked(key);
  cache_unlock();
  return known;
}

void smt_cache_add(const SmtCacheKey *key) {
  if (!g_cache_use) {
    return;
  }
  cache_lock();
  if (!cache_known_locked(key)) {
    cache_insert(&g_cache, key);
    FILE *f = g_cache.path[0] ? fopen(g_cache.path, "ab") : NULL;
    if (f) {
      uint64_t rec[4] = {key->a, key->b, key->length, record_check(key)};
      fwrite(rec, sizeof(rec), 1, f);
      fclose(f);
    }
  }
  cache_unlock();
}
