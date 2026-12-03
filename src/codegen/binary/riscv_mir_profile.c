#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_mir_opt.h"
#include "codegen/binary/riscv_profile.h"
#include "common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RM_PROFILE_TRIP_CAP 4096
#define RM_KEY_ROLE_SHIFT 14
#define RM_KEY_MASK 0x3fff

static MTLC_THREAD_LOCAL const RpFunc *g_rm_profile = NULL;
static MTLC_THREAD_LOCAL const RpFunc *g_rm_profile_paused = NULL;
static MTLC_THREAD_LOCAL int g_rm_profile_ignored = 0;
static MTLC_THREAD_LOCAL int g_rm_profile_depth = 0;
static MTLC_THREAD_LOCAL RpFunc g_rm_counts;
static MTLC_THREAD_LOCAL int g_rm_counts_on = 0;
static MTLC_THREAD_LOCAL int g_rm_counts_held = 0;

int rm_counts_wanted(void) {
  const char *on = getenv("METTLE_RISCV_COUNTS");
  return on && strcmp(on, "1") == 0;
}

static const RpFunc *rm_counts_source(void) {
  return g_rm_profile                         ? g_rm_profile
         : g_rm_counts_on && !g_rm_counts_held && rm_exact_mode()
             ? &g_rm_counts
                                             : NULL;
}

static uint32_t rm_key_mix(uint32_t hash, uint32_t value) {
  return (hash ^ value) * 16777619u;
}

static uint32_t rm_key_name(uint32_t hash, const char *name) {
  while (name && *name) {
    hash = rm_key_mix(hash, (unsigned char)*name++);
  }
  return rm_key_mix(hash, 0);
}

static int rm_keyed(const RmInst *in) {
  return (in->kind == RM_BRANCH && !(in->flags & RM_F_TABLE)) ||
         in->kind == RM_CALL;
}

static uint32_t rm_assign_keys(RmFunc *base, int *count) {
  uint32_t hash = 2166136261u;
  int keys = 0;
  int i;
  for (i = 0; i < base->count; i++) {
    RmInst *in = &base->code[i];
    in->key = 0;
    if (!rm_keyed(in) || keys == RM_KEY_MASK) {
      continue;
    }
    in->key = (unsigned short)++keys;
    in->key_op = in->op;
    hash = rm_key_mix(rm_key_mix(hash, in->kind), in->op);
    if (in->kind == RM_CALL) {
      hash = rm_key_name(hash, in->sym);
    }
  }
  *count = keys;
  return hash;
}

static void rm_profile_ignored(const RvProgram *p, const RvFnInfo *info,
                               const char *why) {
  rv_fact(p->mir_report > 0, RV_FACT_PROFILE, info->fn->name, why, NULL, 0,
          "riscv-profile %s ignored: %s\n", info->fn->name, why);
}

static int rm_profile_loop_ran(const RmFunc *m, const RmCfg *g, int loop) {
  int b;
  for (b = 0; b < g->b.count; b++) {
    const RmInst *last = &m->code[g->b.last[b]];
    int64_t taken;
    int64_t fell;
    if (rm_cfg_in_loop(g, loop, b) && last->kind == RM_BRANCH &&
        (last->key & RM_KEY_MASK) && rm_profile_taken(last, &taken, &fell)) {
      return 1;
    }
  }
  return 0;
}

static int rm_profile_covers(const RmFunc *m) {
  RmCfg g;
  int covered = 1;
  int loop;
  if (!rm_cfg_build(m, &g)) {
    return 0;
  }
  for (loop = 0; covered && loop < g.nloops; loop++) {
    int trips;
    covered = rm_profile_trips(m, &g, g.loop_head[loop], &trips) ||
              !rm_profile_loop_ran(m, &g, loop);
  }
  rm_cfg_free(&g);
  return covered;
}

static void rm_counts_free(void) {
  free(g_rm_counts.keys);
  g_rm_counts.keys = NULL;
  g_rm_counts.key_count = 0;
  g_rm_counts_on = 0;
}

static void rm_counts_note(const RmInst *br, int64_t taken, int64_t fell) {
  int key = br->key & RM_KEY_MASK;
  int role = br->key >> RM_KEY_ROLE_SHIFT;
  RpCount *c;
  int64_t yes;
  int64_t no;
  if (key == 0 || key > g_rm_counts.key_count || role >= RP_ROLES) {
    return;
  }
  if (br->op == br->key_op) {
    yes = taken;
    no = fell;
  } else if (br->op == (unsigned char)rm_invert((RiscvOp)br->key_op)) {
    yes = fell;
    no = taken;
  } else {
    return;
  }
  c = &g_rm_counts.keys[key];
  c->yes += yes;
  c->no += no;
  c->role_yes[role] += yes;
  c->role_no[role] += no;
}

static int rm_counts_exit_known(const RmFunc *m, const RmCfg *g, int from) {
  int a = g->b.succ[from][0];
  int b = g->b.succ[from][1];
  int loop = g->block_loop[from];
  if (a < 0 || b < 0) {
    return 0;
  }
  while (loop >= 0 && rm_cfg_in_loop(g, loop, a) &&
         rm_cfg_in_loop(g, loop, b)) {
    loop = g->loop_parent[loop];
  }
  return loop < 0 || rm_loop_counted(m, g, g->loop_head[loop]);
}

static void rm_counts_gather(const RmFunc *m, const RmCfg *g,
                             const int64_t *freq) {
  int b;
  for (b = 0; b < g->b.count; b++) {
    const RmInst *br = &m->code[g->b.last[b]];
    int64_t taken;
    if (br->kind != RM_BRANCH || (br->flags & RM_F_TABLE) ||
        g->number[b] < 0 || !rm_counts_exit_known(m, g, b)) {
      continue;
    }
    taken = rm_edge_frequency(m, g, freq, b, g->b.label_block[br->obj]);
    rm_counts_note(br, taken, freq[b] - taken);
  }
}

static void rm_counts_begin(const RmFunc *base, int keys) {
  RmFunc c;
  RmCfg g;
  int64_t *freq;
  rm_counts_free();
  if (keys <= 0 || !rm_counts_wanted() || !rm_copy(&c, base)) {
    return;
  }
  g_rm_counts.keys = calloc((size_t)keys + 1, sizeof(RpCount));
  g_rm_counts.key_count = keys;
  if (g_rm_counts.keys && rm_count_form(&c) && rm_cfg_build(&c, &g)) {
    freq = malloc(((size_t)g.b.count + 1) * sizeof(int64_t));
    if (freq) {
      rm_exact_trips(2);
      rm_block_frequencies(&c, &g, freq);
      rm_counts_gather(&c, &g, freq);
      rm_exact_trips(0);
      g_rm_counts_on = 1;
    }
    free(freq);
    rm_cfg_free(&g);
  }
  rm_free(&c);
  if (!g_rm_counts_on) {
    rm_counts_free();
  }
}

void rm_profile_begin(const RvProgram *p, RvFnInfo *info, RmFunc *base) {
  const RpFunc *fn;
  int keys;
  info->key_hash = rm_assign_keys(base, &keys);
  info->key_count = keys;
  g_rm_profile = NULL;
  g_rm_profile_depth = 0;
  g_rm_profile_paused = NULL;
  rm_counts_begin(base, keys);
  if (!riscv_profile_wanted() || g_rm_profile_ignored ||
      rm_pass_skipped("profile")) {
    return;
  }
  fn = riscv_profile_function(info->fn->name);
  if (fn && (fn->hash != info->key_hash || fn->key_count != keys)) {
    rm_profile_ignored(p, info, "its keys differ from the profiled build's");
    return;
  }
  if (fn && fn->bad) {
    rm_profile_ignored(p, info,
                       "its counts do not fit the code they came from");
    return;
  }
  g_rm_profile = fn;
  if (fn && !rm_profile_covers(base)) {
    rm_profile_ignored(p, info, "its counts do not measure every loop it runs");
    g_rm_profile = NULL;
  }
}

int rm_counts_hold(int held) {
  int was = g_rm_counts_held;
  g_rm_counts_held = held;
  return was;
}

void rm_profile_end(void) {
  g_rm_profile = NULL;
  g_rm_profile_depth = 0;
  g_rm_profile_paused = NULL;
  rm_counts_free();
}

int rm_profile_active(void) { return g_rm_profile != NULL; }

void rm_profile_ignore(int ignored) { g_rm_profile_ignored = ignored; }

void rm_profile_pause(int paused) {
  if (paused && g_rm_profile_depth++ == 0) {
    g_rm_profile_paused = g_rm_profile;
    g_rm_profile = NULL;
  } else if (!paused && g_rm_profile_depth > 0 && --g_rm_profile_depth == 0) {
    g_rm_profile = g_rm_profile_paused;
    g_rm_profile_paused = NULL;
  }
}

void rm_profile_role(RmInst *br, int role) {
  if (br->kind == RM_BRANCH && (br->key & RM_KEY_MASK)) {
    br->key = (unsigned short)((br->key & RM_KEY_MASK) |
                               (role << RM_KEY_ROLE_SHIFT));
  }
}

static int rm_profile_factor(const RmInst *br) {
  return br->imm > 1 ? (int)(br->imm < RP_FACTOR_CAP ? br->imm : RP_FACTOR_CAP)
                     : 1;
}

static void rm_profile_unrolled(const RmInst *br, int64_t *taken,
                                int64_t *fell) {
  int factor = rm_profile_factor(br);
  int64_t runs = (*taken + *fell) / factor;
  if (factor > 1 && runs >= *fell) {
    *taken = runs - *fell;
  }
}

static void rm_counts_unrolled(const RmInst *br, int64_t *taken,
                               int64_t *fell) {
  int role = br->key >> RM_KEY_ROLE_SHIFT;
  int factor = rm_profile_factor(br);
  int bottom = role == RP_ROLE_FOLDED || role == RP_ROLE_LATCH;
  if (bottom && *taken >= *fell) {
    *taken -= *fell;
  }
  if (factor > 1 && !bottom) {
    *taken /= factor;
  } else {
    rm_profile_unrolled(br, taken, fell);
  }
}

int rm_profile_same_key(const RmInst *a, const RmInst *b) {
  return (a->key & RM_KEY_MASK) != 0 &&
         (a->key & RM_KEY_MASK) == (b->key & RM_KEY_MASK);
}

static int rm_profile_role_counts(const RpCount *c, int role, int64_t *yes,
                                  int64_t *no) {
  if (role == RP_ROLE_TEST || c->role_yes[role] + c->role_no[role] <= 0) {
    return 0;
  }
  *yes = c->role_yes[role];
  *no = c->role_no[role];
  return 1;
}

static void rm_profile_counts(const RpCount *c, int role, int64_t *yes,
                              int64_t *no) {
  int other = role == RP_ROLE_FOLDED  ? RP_ROLE_LATCH
              : role == RP_ROLE_LATCH ? RP_ROLE_FOLDED
                                      : RP_ROLE_TEST;
  if (!rm_profile_role_counts(c, role, yes, no) &&
      !rm_profile_role_counts(c, other, yes, no)) {
    *yes = c->yes;
    *no = c->no;
  }
}

int rm_profile_taken(const RmInst *br, int64_t *taken, int64_t *fell) {
  const RpFunc *src = rm_counts_source();
  const RpCount *c;
  int key = br->key & RM_KEY_MASK;
  int64_t yes;
  int64_t no;
  if (!src || br->kind != RM_BRANCH || key == 0 || key > src->key_count) {
    return 0;
  }
  c = &src->keys[key];
  rm_profile_counts(c, br->key >> RM_KEY_ROLE_SHIFT, &yes, &no);
  if (yes < 0 || no < 0 || yes + no <= 0) {
    return 0;
  }
  if (br->op == br->key_op) {
    *taken = yes;
    *fell = no;
  } else if (br->op == (unsigned char)rm_invert((RiscvOp)br->key_op)) {
    *taken = no;
    *fell = yes;
  } else {
    return 0;
  }
  if (src == g_rm_profile) {
    rm_profile_unrolled(br, taken, fell);
  } else {
    rm_counts_unrolled(br, taken, fell);
  }
  return 1;
}

int rm_profile_blurred(const RmFunc *m) {
  unsigned char *seen;
  int blurred = 0;
  int i;
  if (!g_rm_profile || g_rm_profile->key_count <= 0) {
    return 0;
  }
  seen = calloc((size_t)g_rm_profile->key_count + 1, 1);
  if (!seen) {
    return 1;
  }
  for (i = 0; i < m->count && !blurred; i++) {
    const RmInst *br = &m->code[i];
    int key = br->key & RM_KEY_MASK;
    if (br->kind != RM_BRANCH || key == 0 || key > g_rm_profile->key_count ||
        (br->key >> RM_KEY_ROLE_SHIFT) == RP_ROLE_GUARD) {
      continue;
    }
    blurred = seen[key];
    seen[key] = 1;
  }
  free(seen);
  return blurred;
}

int rm_profile_measured(const RmInst *br, int64_t *taken, int64_t *fell) {
  return g_rm_profile && rm_profile_taken(br, taken, fell);
}

void rm_profile_retest(RmInst *br, RiscvOp op) {
  if (br->key && br->op == br->key_op) {
    br->key_op = (unsigned char)op;
  } else if (br->key &&
             br->op == (unsigned char)rm_invert((RiscvOp)br->key_op)) {
    br->key_op = (unsigned char)rm_invert(op);
  } else {
    br->key = 0;
  }
  br->op = (unsigned char)op;
}

int rm_profile_edge(const RmCfg *g, const RmInst *br, int to, int64_t freq,
                    int64_t *share) {
  int64_t taken;
  int64_t fell;
  int64_t n;
  if (!rm_profile_taken(br, &taken, &fell)) {
    return 0;
  }
  n = g->b.label_block[br->obj] == to ? taken : fell;
  *share = (int64_t)((double)freq * (double)n / (double)(taken + fell));
  return 1;
}

static int rm_profile_ratio(int64_t stay, int64_t leave, int *trips) {
  int64_t t;
  if (stay + leave <= 0) {
    return 0;
  }
  t = leave > 0 ? (stay + leave) / leave : RM_PROFILE_TRIP_CAP;
  *trips = (int)(t < 1 ? 1 : t > RM_PROFILE_TRIP_CAP ? RM_PROFILE_TRIP_CAP : t);
  return 1;
}

static int rm_profile_exit_trips(const RmFunc *m, const RmCfg *g, int head,
                                 int *trips) {
  const RmInst *br = &m->code[g->b.last[head]];
  int loop = g->block_loop[head];
  int64_t taken;
  int64_t fell;
  int inside;
  if (loop < 0 || g->b.last[head] + 1 >= m->count ||
      !rm_profile_taken(br, &taken, &fell)) {
    return 0;
  }
  inside = rm_cfg_in_loop(g, loop, g->b.label_block[br->obj]);
  if (inside == rm_cfg_in_loop(g, loop, g->b.block_of[g->b.last[head] + 1])) {
    return 0;
  }
  return rm_profile_ratio(inside ? taken : fell, inside ? fell : taken, trips);
}

int rm_profile_trips(const RmFunc *m, const RmCfg *g, int head, int *trips) {
  int64_t back = 0;
  int64_t out = 0;
  int p;
  if (!rm_counts_source()) {
    return 0;
  }
  for (p = g->pred_start[head]; p < g->pred_start[head + 1]; p++) {
    int pred = g->pred_list[p];
    const RmInst *br = &m->code[g->b.last[pred]];
    int64_t taken;
    int64_t fell;
    int to_head;
    if (!rm_cfg_dominates(g, head, pred)) {
      continue;
    }
    if (!rm_profile_taken(br, &taken, &fell)) {
      return rm_profile_exit_trips(m, g, head, trips);
    }
    to_head = g->b.label_block[br->obj] == head;
    back += to_head ? taken : fell;
    out += to_head ? fell : taken;
  }
  return rm_profile_ratio(back, out, trips);
}

int rm_profile_cycle(const RmFunc *m, const RmCfg *g, int loop, int64_t *stay,
                     int64_t *leave) {
  int head = g->loop_head[loop];
  int exits = 0;
  int k;
  *stay = 0;
  *leave = 0;
  if (!g_rm_profile) {
    return 0;
  }
  for (k = 0; k < g->b.count; k++) {
    const RmInst *br = &m->code[g->b.last[k]];
    int a = g->b.succ[k][0];
    int b = g->b.succ[k][1];
    int64_t taken;
    int64_t fell;
    int to_head;
    if (!rm_cfg_in_loop(g, loop, k) ||
        ((a < 0 || rm_cfg_in_loop(g, loop, a)) &&
         (b < 0 || rm_cfg_in_loop(g, loop, b)))) {
      continue;
    }
    if (a < 0 || b < 0 || (a != head && b != head && k != head) ||
        (k == head && exits > 0) || (exits < 0 && k != head) ||
        !rm_profile_taken(br, &taken, &fell)) {
      return 0;
    }
    to_head = rm_cfg_in_loop(g, loop, g->b.label_block[br->obj]);
    *stay += to_head ? taken : fell;
    *leave += to_head ? fell : taken;
    exits = k == head ? -1 : exits + 1;
  }
  return *leave > 0;
}

int rm_profile_note_flow(RvProgram *p, const RvFnInfo *info, const RmInst *in,
                         size_t item) {
  int flip;
  int key = in->key & RM_KEY_MASK;
  if (!info || !key || !riscv_profile_map_path() ||
      (in->kind != RM_CALL && in->kind != RM_BRANCH)) {
    return 1;
  }
  if (in->kind == RM_CALL) {
    return riscv_profile_note((size_t)(info - p->fns), 1, key, item, 0);
  }
  if (in->op == in->key_op) {
    flip = 0;
  } else if (in->op == (unsigned char)rm_invert((RiscvOp)in->key_op)) {
    flip = 1;
  } else {
    return 1;
  }
  flip |= (in->key >> RM_KEY_ROLE_SHIFT) << 1;
  flip |= (rm_profile_factor(in) - 1) << 3;
  return riscv_profile_note((size_t)(info - p->fns), 0, key, item, flip);
}
