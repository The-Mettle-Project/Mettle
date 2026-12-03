#include "codegen/binary/riscv_mir.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  int *v;
  int n;
  int cap;
} RmSet;

typedef struct {
  const RmFunc *m;
  int nloc;
  char *why;
  size_t why_size;
  int failed;
} RmChecker;

static int rm_set_find(const RmSet *s, int x) {
  int lo = 0;
  int hi = s->n;
  while (lo < hi) {
    int mid = (lo + hi) / 2;
    if (s->v[mid] < x) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo;
}

static int rm_set_has(const RmSet *s, int x) {
  int at = rm_set_find(s, x);
  return at < s->n && s->v[at] == x;
}

static int rm_set_reserve(RmSet *s, int n) {
  if (n > s->cap) {
    int cap = s->cap ? s->cap : 4;
    int *grown;
    while (cap < n) {
      cap *= 2;
    }
    grown = realloc(s->v, (size_t)cap * sizeof(int));
    if (!grown) {
      return 0;
    }
    s->v = grown;
    s->cap = cap;
  }
  return 1;
}

static int rm_set_add(RmSet *s, int x) {
  int at = rm_set_find(s, x);
  if (at < s->n && s->v[at] == x) {
    return 1;
  }
  if (!rm_set_reserve(s, s->n + 1)) {
    return 0;
  }
  memmove(&s->v[at + 1], &s->v[at], (size_t)(s->n - at) * sizeof(int));
  s->v[at] = x;
  s->n++;
  return 1;
}

static void rm_set_remove(RmSet *s, int x) {
  int at = rm_set_find(s, x);
  if (at < s->n && s->v[at] == x) {
    memmove(&s->v[at], &s->v[at + 1], (size_t)(s->n - at - 1) * sizeof(int));
    s->n--;
  }
}

static int rm_set_assign(RmSet *to, const RmSet *from) {
  if (to == from) {
    return 1;
  }
  if (!rm_set_reserve(to, from->n)) {
    return 0;
  }
  if (from->n) {
    memcpy(to->v, from->v, (size_t)from->n * sizeof(int));
  }
  to->n = from->n;
  return 1;
}

static int rm_set_intersect(RmSet *to, const RmSet *with) {
  int i;
  int j = 0;
  int changed = 0;
  for (i = 0; i < to->n; i++) {
    if (rm_set_has(with, to->v[i])) {
      to->v[j++] = to->v[i];
    } else {
      changed = 1;
    }
  }
  to->n = j;
  return changed;
}

static RmSet *rm_state_new(int nloc) {
  return calloc((size_t)nloc, sizeof(RmSet));
}

static void rm_state_free(RmSet *st, int nloc) {
  int i;
  if (!st) {
    return;
  }
  for (i = 0; i < nloc; i++) {
    free(st[i].v);
  }
  free(st);
}

static int rm_state_copy(RmSet *to, const RmSet *from, int nloc) {
  int i;
  for (i = 0; i < nloc; i++) {
    if (!rm_set_assign(&to[i], &from[i])) {
      return 0;
    }
  }
  return 1;
}

static int rm_tracked(int reg) { return rm_is_vreg(reg) || rm_in_pool(reg); }

static int rm_loc(const RmChecker *c, int reg) {
  return rm_is_vreg(reg) ? c->m->color[reg - RM_VREG0] : reg;
}

static int rm_ident(const RmChecker *c, int reg) {
  return rm_origin(c->m, reg);
}

static int rm_fail(RmChecker *c, int at, const char *fmt, int a, int b) {
  char detail[96];
  if (!c->failed) {
    snprintf(detail, sizeof(detail), fmt, a, b);
    snprintf(c->why, c->why_size, "machine instruction %d: %s", at, detail);
  }
  c->failed = 1;
  return 0;
}

static int rm_check_uses(RmChecker *c, const RmInst *in, int at,
                         const RmSet *st) {
  int regs[40];
  int n = rm_uses(in, regs);
  int i;
  for (i = 0; i < n; i++) {
    int r = regs[i];
    int loc;
    if (!rm_tracked(r)) {
      continue;
    }
    loc = rm_loc(c, r);
    if (loc < 0 || loc >= 32) {
      return rm_fail(c, at, "v%d has no register (%d)", r, loc);
    }
    if (!rm_set_has(&st[loc], rm_ident(c, r))) {
      return rm_fail(c, at, "reads v%d from x%d, which does not hold it",
                     rm_ident(c, r), loc);
    }
  }
  if (in->kind == RM_STORE_SYM && rm_tracked(in->rs2) &&
      rm_loc(c, in->rd) == rm_loc(c, in->rs2)) {
    return rm_fail(c, at, "the address and the value share x%d%s",
                   rm_loc(c, in->rd), 0);
  }
  return 1;
}

static int rm_kill(RmChecker *c, RmSet *st, int ident) {
  int i;
  for (i = 0; i < c->nloc; i++) {
    rm_set_remove(&st[i], ident);
  }
  return 1;
}

static int rm_define(RmChecker *c, RmSet *st, int reg) {
  int loc = rm_loc(c, reg);
  if (loc < 0 || loc >= 32) {
    c->failed = 1;
    return 0;
  }
  rm_kill(c, st, rm_ident(c, reg));
  st[loc].n = 0;
  return rm_set_add(&st[loc], rm_ident(c, reg));
}

static int rm_move(RmChecker *c, RmSet *st, const RmInst *in) {
  RmSet fresh;
  int ok;
  int to = rm_loc(c, in->rd);
  memset(&fresh, 0, sizeof(fresh));
  ok = to >= 0 && to < 32 && rm_set_assign(&fresh, &st[rm_loc(c, in->rs1)]) &&
       rm_set_add(&fresh, rm_ident(c, in->rd));
  if (ok) {
    rm_kill(c, st, rm_ident(c, in->rd));
    ok = rm_set_assign(&st[to], &fresh);
  }
  free(fresh.v);
  return ok;
}

static int rm_transfer(RmChecker *c, RmSet *st, const RmInst *in) {
  int regs[40];
  int n;
  int i;
  if (in->flags & RM_F_RELOAD) {
    int to = rm_loc(c, in->rd);
    return to >= 0 && to < 32 && rm_set_assign(&st[to], &st[32 + in->obj]);
  }
  if (in->flags & RM_F_SPILL) {
    return rm_set_assign(&st[32 + in->obj], &st[rm_loc(c, in->rs2)]);
  }
  if (in->kind == RM_MV && rm_tracked(in->rd) && rm_tracked(in->rs1)) {
    return rm_move(c, st, in);
  }
  n = rm_defs(in, regs);
  for (i = 0; i < n; i++) {
    if (rm_tracked(regs[i]) && !rm_define(c, st, regs[i])) {
      return 0;
    }
  }
  return 1;
}

static int rm_check_reload(RmChecker *c, const RmInst *in, int at,
                           const RmSet *st) {
  if (!(in->flags & RM_F_RELOAD)) {
    return 1;
  }
  if (!rm_set_has(&st[32 + in->obj], rm_ident(c, in->rd))) {
    return rm_fail(c, at, "reloads v%d from a slot (%d) that does not hold it",
                   rm_ident(c, in->rd), in->obj);
  }
  return 1;
}

static int rm_run_block(RmChecker *c, const RmBlocks *b, int k, RmSet *st,
                        int check) {
  int i;
  for (i = b->first[k]; i <= b->last[k]; i++) {
    const RmInst *in = &c->m->code[i];
    if (check && (!rm_check_uses(c, in, i, st) ||
                  !rm_check_reload(c, in, i, st))) {
      return 0;
    }
    if (!rm_transfer(c, st, in)) {
      return check ? rm_fail(c, i, "cannot follow the value (%d%d)", 0, 0)
                   : 0;
    }
  }
  return 1;
}

static int rm_merge(RmChecker *c, RmSet **entry, int t, const RmSet *st,
                    int *queued) {
  int changed = 0;
  int i;
  if (!entry[t]) {
    entry[t] = rm_state_new(c->nloc);
    if (!entry[t] || !rm_state_copy(entry[t], st, c->nloc)) {
      return 0;
    }
    changed = 1;
  } else {
    for (i = 0; i < c->nloc; i++) {
      changed |= rm_set_intersect(&entry[t][i], &st[i]);
    }
  }
  if (changed) {
    queued[t] = 1;
  }
  return 1;
}

static int rm_next_queued(const int *queued, int count) {
  int k;
  for (k = 0; k < count; k++) {
    if (queued[k]) {
      return k;
    }
  }
  return -1;
}

static int rm_solve(RmChecker *c, const RmBlocks *b, RmSet **entry,
                    RmSet *st, int *queued) {
  int k;
  queued[0] = 1;
  while ((k = rm_next_queued(queued, b->count)) >= 0) {
    int j;
    queued[k] = 0;
    if (!rm_state_copy(st, entry[k], c->nloc) ||
        !rm_run_block(c, b, k, st, 0)) {
      return 0;
    }
    for (j = 0; j < 2; j++) {
      int t = b->succ[k][j];
      if (t >= 0 && !rm_merge(c, entry, t, st, queued)) {
        return 0;
      }
    }
  }
  return 1;
}

static int rm_check_blocks(RmChecker *c, const RmBlocks *b) {
  RmSet **entry = calloc((size_t)b->count + 1, sizeof(RmSet *));
  int *queued = calloc((size_t)b->count + 1, sizeof(int));
  RmSet *st = rm_state_new(c->nloc);
  int ok = entry && queued && st && b->count > 0;
  int k;
  if (ok) {
    entry[0] = rm_state_new(c->nloc);
    ok = entry[0] != NULL && rm_solve(c, b, entry, st, queued);
  }
  for (k = 0; ok && k < b->count; k++) {
    if (entry[k]) {
      ok = rm_state_copy(st, entry[k], c->nloc) && rm_run_block(c, b, k, st, 1);
    }
  }
  for (k = 0; entry && k < b->count; k++) {
    rm_state_free(entry[k], c->nloc);
  }
  free(entry);
  free(queued);
  rm_state_free(st, c->nloc);
  return ok;
}

static int rm_check_e_list(RmChecker *c, int at, const int *regs, int n) {
  int i;
  for (i = 0; i < n; i++) {
    int loc = rm_loc(c, regs[i]);
    if (loc >= RISCV_E_REG_COUNT && loc < 32) {
      return rm_fail(c, at, "names x%d; RV32E has %d registers", loc,
                     RISCV_E_REG_COUNT);
    }
  }
  return 1;
}

static int rm_check_e(RmChecker *c) {
  int regs[40];
  int i;
  for (i = 0; rm_e() && i < c->m->count; i++) {
    const RmInst *in = &c->m->code[i];
    if (!rm_check_e_list(c, i, regs, rm_uses(in, regs)) ||
        !rm_check_e_list(c, i, regs, rm_defs(in, regs))) {
      return 0;
    }
  }
  return 1;
}

int rm_check(const RmFunc *m, char *why, size_t why_size) {
  RmChecker c;
  RmBlocks b;
  int ok;
  memset(&c, 0, sizeof(c));
  c.m = m;
  c.nloc = 32 + m->nobj;
  c.why = why;
  c.why_size = why_size;
  if (!m->color) {
    snprintf(why, why_size, "no allocation to check");
    return 0;
  }
  if (!rm_blocks_build(m, &b)) {
    snprintf(why, why_size, "out of memory checking the allocation");
    return 0;
  }
  ok = rm_check_e(&c) && rm_check_blocks(&c, &b);
  rm_blocks_free(&b);
  if (!ok && !c.failed) {
    snprintf(why, why_size, "out of memory checking the allocation");
  }
  return ok;
}
