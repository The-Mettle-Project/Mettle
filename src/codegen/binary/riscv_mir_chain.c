#include "codegen/binary/riscv_core.h"
#include "codegen/binary/riscv_mir_objective.h"
#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RM_CHAIN_OPEN_RATIO 8
#define RM_CHAIN_OPENS 32

typedef struct {
  int count;
  int *first;
  int *last;
  int *head_of;
  int *next;
  int *prev;
  int *group;
  int64_t *heat;
} RmChains;

static void rm_chains_free(RmChains *c) {
  free(c->first);
  free(c->last);
  free(c->head_of);
  free(c->next);
  free(c->prev);
  free(c->group);
  free(c->heat);
  memset(c, 0, sizeof(*c));
}

static int rm_chain_movable(const RmFunc *m) {
  int i;
  if (m->count < 2 || (m->code[m->count - 1].kind != RM_JUMP &&
                       m->code[m->count - 1].kind != RM_RET)) {
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_TABLE ||
        (in->flags & (RM_F_TABLE | RM_F_ASM_BLOCK | RM_F_ALIGNED))) {
      return 0;
    }
  }
  return 1;
}

static int rm_chains_alloc(RmChains *c, const RmFunc *m) {
  size_t n = (size_t)m->count + 1;
  c->first = malloc(n * sizeof(int));
  c->last = malloc(n * sizeof(int));
  c->head_of = malloc(((size_t)m->nlabel + 1) * sizeof(int));
  c->next = malloc(n * sizeof(int));
  c->prev = malloc(n * sizeof(int));
  c->group = malloc(n * sizeof(int));
  c->heat = calloc(n, sizeof(int64_t));
  return c->first && c->last && c->head_of && c->next && c->prev &&
         c->group && c->heat;
}

static int rm_chains_split(RmChains *c, const RmFunc *m) {
  int start = 0;
  int i;
  if (!rm_chains_alloc(c, m)) {
    return 0;
  }
  for (i = 0; i <= m->nlabel; i++) {
    c->head_of[i] = -1;
  }
  for (i = 0; i < m->count; i++) {
    int k = m->code[i].kind;
    if (k != RM_JUMP && k != RM_RET) {
      continue;
    }
    c->first[c->count] = start;
    c->last[c->count] = i;
    c->next[c->count] = -1;
    c->prev[c->count] = -1;
    c->group[c->count] = c->count;
    c->count++;
    start = i + 1;
  }
  for (i = 1; i < c->count; i++) {
    int at = c->first[i];
    while (at <= c->last[i] && m->code[at].kind == RM_LABEL) {
      c->head_of[m->code[at].obj] = i;
      at++;
    }
  }
  return 1;
}

static int rm_chain_group(RmChains *c, int s) {
  while (c->group[s] != s) {
    c->group[s] = c->group[c->group[s]];
    s = c->group[s];
  }
  return s;
}

static int rm_chain_target(const RmChains *c, const RmFunc *m, int s) {
  const RmInst *end = &m->code[c->last[s]];
  int t;
  if (end->kind != RM_JUMP || end->obj < 0 || end->obj > m->nlabel) {
    return -1;
  }
  t = c->head_of[end->obj];
  return t > 0 && t != s ? t : -1;
}

static void rm_chains_heat(RmChains *c, const RmFunc *m) {
  RmCfg g;
  int64_t *freq;
  int s;
  if (!rm_cfg_build(m, &g)) {
    return;
  }
  freq = malloc(((size_t)g.b.count + 1) * sizeof(int64_t));
  if (freq) {
    rm_exact_frequencies(m, &g, freq);
    for (s = 0; s < c->count; s++) {
      int b = g.b.block_of[c->last[s]];
      c->heat[s] = b >= 0 ? freq[b] + 1 : 0;
    }
  }
  free(freq);
  rm_cfg_free(&g);
}

static int rm_chains_link(RmChains *c, const RmFunc *m) {
  int linked = 0;
  for (;;) {
    int best = -1;
    int64_t heat = 0;
    int s;
    for (s = 0; s < c->count; s++) {
      int t = rm_chain_target(c, m, s);
      if (t < 0 || c->next[s] >= 0 || c->prev[t] >= 0 ||
          rm_chain_group(c, s) == rm_chain_group(c, t) || c->heat[s] <= heat) {
        continue;
      }
      best = s;
      heat = c->heat[s];
    }
    if (best < 0) {
      return linked;
    }
    s = rm_chain_target(c, m, best);
    c->next[best] = s;
    c->prev[s] = best;
    c->group[rm_chain_group(c, s)] = rm_chain_group(c, best);
    linked++;
  }
}

static int rm_chains_emit(RmFunc *m, const RmChains *c) {
  RmInst *out = malloc(((size_t)m->count + 1) * sizeof(*out));
  int n = 0;
  int s;
  if (!out) {
    return 0;
  }
  for (s = 0; s < c->count; s++) {
    int k;
    if (c->prev[s] >= 0) {
      continue;
    }
    for (k = s; k >= 0; k = c->next[k]) {
      int i;
      for (i = c->first[k]; i <= c->last[k]; i++) {
        out[n++] = m->code[i];
      }
    }
  }
  if (n != m->count) {
    free(out);
    return 0;
  }
  free(m->code);
  m->code = out;
  m->cap = m->count + 1;
  return 1;
}

static int rm_chain_open_one(RmFunc *t) {
  RmCfg g;
  int64_t *freq;
  int found = -1;
  int label = -1;
  int i;
  if (!rm_cfg_build(t, &g)) {
    return 0;
  }
  freq = malloc(((size_t)g.b.count + 1) * sizeof(int64_t));
  if (freq) {
    rm_exact_frequencies(t, &g, freq);
    for (i = 1; i < t->count && found < 0; i++) {
      int j;
      int pb;
      int tb;
      int lp;
      if (t->code[i].kind != RM_LABEL || t->code[i - 1].kind == RM_JUMP ||
          t->code[i - 1].kind == RM_RET || t->code[i - 1].kind == RM_LABEL ||
          t->code[i - 1].kind == RM_ENTRY) {
        continue;
      }
      pb = g.b.block_of[i - 1];
      tb = g.b.label_block[t->code[i].obj];
      lp = tb >= 0 ? g.block_loop[tb] : -1;
      if (pb < 0 || lp < 0 || rm_cfg_in_loop(&g, lp, pb)) {
        continue;
      }
      for (j = 0; j < t->count; j++) {
        if (t->code[j].kind == RM_JUMP && t->code[j].obj == t->code[i].obj &&
            g.b.block_of[j] >= 0 &&
            rm_cfg_in_loop(&g, lp, g.b.block_of[j]) &&
            freq[g.b.block_of[j]] / RM_CHAIN_OPEN_RATIO > freq[pb]) {
          found = i;
          label = t->code[i].obj;
          break;
        }
      }
    }
  }
  free(freq);
  rm_cfg_free(&g);
  if (found >= 0) {
    RmInst in;
    rm_fill(&in, RM_JUMP, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
            label);
    return rm_insert(t, found, &in);
  }
  return 0;
}

static int rm_chain_trial(RmFunc *t) {
  RmChains c;
  int ok;
  int opened = 0;
  while (opened < RM_CHAIN_OPENS && rm_chain_open_one(t)) {
    opened++;
  }
  memset(&c, 0, sizeof(c));
  ok = rm_chains_split(&c, t);
  if (ok) {
    rm_chains_heat(&c, t);
    ok = rm_chains_link(&c, t) > 0 && rm_chains_emit(t, &c);
  }
  rm_chains_free(&c);
  if (!ok) {
    return 0;
  }
  rm_simplify_jumps(t);
  return !t->failed;
}

static int64_t rm_chain_back_weight(const RmFunc *m) {
  RmCfg g;
  int64_t *freq;
  int *at = malloc(((size_t)m->nlabel + 1) * sizeof(int));
  int64_t total = 0;
  int i;
  if (!at || !rm_cfg_build(m, &g)) {
    free(at);
    return -1;
  }
  freq = malloc(((size_t)g.b.count + 1) * sizeof(int64_t));
  if (!freq) {
    total = -1;
  } else {
    rm_exact_frequencies(m, &g, freq);
    for (i = 0; i <= m->nlabel; i++) {
      at[i] = m->count;
    }
    for (i = 0; i < m->count; i++) {
      if (m->code[i].kind == RM_LABEL) {
        at[m->code[i].obj] = i;
      }
    }
    for (i = 0; i < m->count; i++) {
      const RmInst *in = &m->code[i];
      if (in->kind == RM_BRANCH && in->obj >= 0 && in->obj <= m->nlabel &&
          at[in->obj] < i && g.b.block_of[i] >= 0) {
        total += freq[g.b.block_of[i]];
      }
    }
  }
  free(freq);
  free(at);
  rm_cfg_free(&g);
  return total;
}

static int rm_chain_no_slower(const RmFunc *trial, const RmFunc *m) {
  int core = rm_core();
  int ok = 1;
  int k;
  for (k = 0; k < RISCV_CORE_COUNT && ok; k++) {
    int64_t before;
    int64_t after;
    rm_set_core(k);
    before = rm_exact_weight(m);
    after = rm_exact_weight(trial);
    ok = before >= 0 && after >= 0 && after <= before;
  }
  rm_set_core(core);
  if (ok) {
    int64_t before = rm_chain_back_weight(m);
    int64_t after = rm_chain_back_weight(trial);
    ok = before >= 0 && after >= 0 && after <= before;
  }
  return ok;
}

int rm_place_chains(RmFunc *m) {
  RmFunc trial;
  int kept = 0;
  if ((rm_objective() == RM_OBJECTIVE_BALANCED && m->thrifty) ||
      !rm_chain_movable(m) || !rm_copy(&trial, m)) {
    return 0;
  }
  if (rm_chain_trial(&trial) && rm_chain_no_slower(&trial, m)) {
    RmFunc old = *m;
    *m = trial;
    trial = old;
    kept = 1;
  }
  rm_free(&trial);
  return kept;
}
