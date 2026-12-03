#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RM_CONST_ROUNDS 32
#define RM_CONST_SAVE_WEIGHT 3072

typedef struct {
  RmFunc *m;
  RmCfg g;
  uint32_t *in;
  uint32_t *out;
  uint32_t written;
  int64_t *freq;
  int64_t *shared;
  int64_t want_gain;
  int want_loop;
  int want_at;
  int64_t leaf_gain;
  int leaf_loop;
  int leaf_at;
  unsigned char *grp;
  int *grp_at;
  int grp_n;
  signed char *owned;
  int owned_loop;
} RmHeld;

static int rm_held_color(const RmFunc *m, int reg) {
  int c = rm_is_vreg(reg) ? m->color[reg - RM_VREG0] : reg;
  return c >= 0 && c < 32 ? c : -1;
}

static uint32_t rm_held_mask(const RmFunc *m, const int *regs, int n) {
  uint32_t mask = 0;
  int k;
  for (k = 0; k < n; k++) {
    int c = rm_held_color(m, regs[k]);
    if (c > 0) {
      mask |= 1u << c;
    }
  }
  return mask;
}

static uint32_t rm_held_uses(const RmFunc *m, const RmInst *in) {
  int regs[40];
  return rm_held_mask(m, regs, rm_uses(in, regs));
}

static uint32_t rm_held_defs(const RmFunc *m, const RmInst *in) {
  int regs[40];
  return rm_held_mask(m, regs, rm_defs(in, regs));
}

static void rm_held_free(RmHeld *h) {
  rm_cfg_free(&h->g);
  free(h->in);
  free(h->out);
  free(h->freq);
  free(h->shared);
  free(h->grp);
  free(h->grp_at);
  free(h->owned);
}

static int rm_held_build(RmHeld *h, RmFunc *m) {
  int nb;
  int changed = 1;
  int k;
  int i;
  memset(h, 0, sizeof(*h));
  h->m = m;
  h->want_at = -1;
  h->leaf_at = -1;
  h->owned_loop = -1;
  if (!rm_cfg_build(m, &h->g)) {
    return 0;
  }
  nb = h->g.b.count;
  h->in = calloc((size_t)nb + 1, sizeof(uint32_t));
  h->out = calloc((size_t)nb + 1, sizeof(uint32_t));
  h->grp = calloc((size_t)(m->nvreg - RM_VREG0) + 1, 1);
  h->grp_at = malloc(((size_t)m->count + 1) * sizeof(int));
  h->owned = malloc((size_t)m->count + 1);
  if (!h->in || !h->out || !h->grp || !h->grp_at || !h->owned) {
    rm_held_free(h);
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    h->written |= rm_held_defs(m, &m->code[i]);
  }
  while (changed) {
    changed = 0;
    for (k = nb - 1; k >= 0; k--) {
      uint32_t live = 0;
      int j;
      for (j = 0; j < 2; j++) {
        int t = h->g.b.succ[k][j];
        live |= t >= 0 ? h->in[t] : 0;
      }
      h->out[k] = live;
      for (i = h->g.b.last[k]; i >= h->g.b.first[k]; i--) {
        live &= ~rm_held_defs(m, &m->code[i]);
        live |= rm_held_uses(m, &m->code[i]);
      }
      changed |= live != h->in[k];
      h->in[k] = live;
    }
  }
  return 1;
}

static int rm_const_same(const RmInst *in, const RmInst *li) {
  return in->kind == RM_LI && in->rd == li->rd && in->imm == li->imm &&
         in->flags == li->flags;
}

static int rm_const_touches(const RmInst *in, int reg) {
  int regs[40];
  int n = rm_uses(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    if (regs[k] == reg) {
      return 1;
    }
  }
  n = rm_defs(in, regs);
  for (k = 0; k < n; k++) {
    if (regs[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static int rm_group_touches(const RmHeld *h, const RmInst *in) {
  int k;
  for (k = 0; k < h->grp_n; k++) {
    if (rm_const_touches(in, h->m->code[h->grp_at[k]].rd)) {
      return 1;
    }
  }
  return 0;
}

static int rm_defines_reg(const RmInst *in, int reg) {
  int regs[40];
  int n = rm_defs(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    if (regs[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static int rm_const_kin(const RmFunc *m, const RmInst *in, int reg) {
  int regs[80];
  int n = rm_uses(in, regs);
  int k;
  n += rm_defs(in, regs + n);
  for (k = 0; k < n; k++) {
    if (regs[k] != reg && rm_is_vreg(regs[k]) &&
        rm_origin(m, regs[k]) == rm_origin(m, reg)) {
      return 1;
    }
  }
  return 0;
}

static int rm_const_weigh(RmHeld *h);

static int rm_const_owned(const RmHeld *h, int loop, int at) {
  const RmFunc *m = h->m;
  const RmInst *li = &m->code[at];
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int inside = rm_cfg_in_loop(&h->g, loop, h->g.b.block_of[i]);
    if (rm_const_kin(m, in, li->rd)) {
      return 0;
    }
    if (!rm_const_touches(in, li->rd)) {
      continue;
    }
    if (!inside || (rm_defines_reg(in, li->rd) && !rm_const_same(in, li))) {
      return 0;
    }
  }
  return 1;
}

static int rm_const_owned_at(RmHeld *h, int loop, int at) {
  if (h->owned[at] < 0) {
    h->owned[at] = (signed char)rm_const_owned(h, loop, at);
  }
  return h->owned[at];
}

static int rm_const_member(RmHeld *h, int loop, int at, int j) {
  const RmInst *li = &h->m->code[at];
  const RmInst *in = &h->m->code[j];
  int block = h->g.b.block_of[j];
  return in->kind == RM_LI && rm_is_vreg(in->rd) && in->imm == li->imm &&
         in->flags == li->flags && !(in->flags & RM_F_DEAD) &&
         h->g.number[block] >= 0 && rm_cfg_in_loop(&h->g, loop, block) &&
         rm_const_owned_at(h, loop, j);
}

static int rm_const_group(RmHeld *h, int loop, int at) {
  const RmFunc *m = h->m;
  int j;
  h->grp_n = 0;
  if (h->owned_loop != loop) {
    memset(h->owned, -1, (size_t)m->count + 1);
    h->owned_loop = loop;
  }
  if (!rm_const_owned_at(h, loop, at)) {
    return 0;
  }
  h->grp_at[h->grp_n++] = at;
  for (j = 0; j < m->count && !rm_pass_skipped("constant-groups"); j++) {
    if (j != at && m->code[j].rd != m->code[at].rd &&
        rm_const_member(h, loop, at, j)) {
      h->grp_at[h->grp_n++] = j;
    }
  }
  return 1;
}

static int64_t rm_const_gain(RmHeld *h, int loop) {
  int64_t gain = 0;
  int k;
  if (!rm_const_weigh(h)) {
    return -1;
  }
  for (k = 0; k < h->grp_n; k++) {
    gain += h->freq[h->g.b.block_of[h->grp_at[k]]];
  }
  return gain - h->freq[h->g.loop_pre[loop]];
}

static int rm_const_register_free(const RmHeld *h, int loop, int q) {
  const RmFunc *m = h->m;
  uint32_t bit = 1u << q;
  int pre = h->g.loop_pre[loop];
  const RmInst *leave = &m->code[h->g.b.last[pre]];
  int k;
  int i;
  if ((h->out[pre] & bit) || (h->in[h->g.loop_head[loop]] & bit) ||
      (rm_ends_block(leave) &&
       ((rm_held_uses(m, leave) | rm_held_defs(m, leave)) & bit))) {
    return 0;
  }
  for (k = 0; k < h->g.b.count; k++) {
    if (!rm_cfg_in_loop(&h->g, loop, k)) {
      continue;
    }
    for (i = h->g.b.first[k]; i <= h->g.b.last[k]; i++) {
      const RmInst *in = &m->code[i];
      if (rm_group_touches(h, in)) {
        continue;
      }
      if ((rm_held_defs(m, in) | rm_held_uses(m, in)) & bit) {
        return 0;
      }
    }
  }
  return 1;
}

static int rm_const_register(const RmHeld *h, int loop, int at) {
  const RmFunc *m = h->m;
  int own = rm_held_color(m, m->code[at].rd);
  uint32_t allowed = (h->written | rm_caller_saved_mask()) & rm_pool_mask();
  int q;
  if (own > 0 && rm_const_register_free(h, loop, own)) {
    return own;
  }
  for (q = 5; q < 32; q++) {
    if (q != own && ((allowed >> q) & 1u) &&
        rm_const_register_free(h, loop, q)) {
      return q;
    }
  }
  return -1;
}

static void rm_const_retarget(RmInst *in, int from, int to) {
  int defines = rm_defines_reg(in, from);
  int regs[40];
  int n = rm_uses(in, regs);
  int k;
  int uses_first = 0;
  int uses_second = 0;
  for (k = 0; k < n; k++) {
    uses_first |= regs[k] == from && in->rs1 == from;
    uses_second |= regs[k] == from && in->rs2 == from;
  }
  if (defines && in->rd == from) {
    in->rd = to;
  }
  if (uses_first) {
    in->rs1 = to;
  }
  if (uses_second) {
    in->rs2 = to;
  }
}

static void rm_const_rename(RmHeld *h, int to) {
  RmFunc *m = h->m;
  int k;
  int i;
  for (k = 1; k < h->grp_n; k++) {
    int from = m->code[h->grp_at[k]].rd;
    for (i = 0; i < m->count; i++) {
      if (rm_const_touches(&m->code[i], from)) {
        rm_const_retarget(&m->code[i], from, to);
      }
    }
  }
}

static int rm_const_hoist(RmHeld *h, int loop, int at, int q) {
  RmFunc *m = h->m;
  RmInst li = m->code[at];
  int where = rm_cfg_insert_point(m, &h->g, h->g.loop_pre[loop]);
  int i;
  rm_const_rename(h, li.rd);
  for (i = 0; i < m->count; i++) {
    if (rm_const_same(&m->code[i], &li)) {
      m->code[i].flags |= RM_F_DEAD;
    }
  }
  m->color[li.rd - RM_VREG0] = q;
  if (!rm_insert(m, where, &li)) {
    return 0;
  }
  rm_compact(m);
  return 1;
}

static uint32_t rm_const_unused_saved(const RmHeld *h) {
  return rm_pool_mask() & ~rm_caller_saved_mask() & ~h->written;
}

static int rm_const_leaf(const RmHeld *h, int loop) {
  int l;
  for (l = 0; l < h->g.nloops; l++) {
    if (h->g.loop_parent[l] == loop) {
      return 0;
    }
  }
  return 1;
}

static int rm_const_weigh(RmHeld *h) {
  if (h->freq) {
    return 1;
  }
  h->freq = malloc(((size_t)h->g.b.count + 1) * sizeof(int64_t));
  h->shared = calloc((size_t)h->g.nloops + 1, sizeof(int64_t));
  if (!h->freq || !h->shared) {
    free(h->freq);
    h->freq = NULL;
    return 0;
  }
  rm_exact_frequencies(h->m, &h->g, h->freq);
  return 1;
}

static int rm_const_calls(const RmHeld *h, int loop) {
  int k;
  int i;
  for (k = 0; k < h->g.b.count; k++) {
    if (!rm_cfg_in_loop(&h->g, loop, k)) {
      continue;
    }
    for (i = h->g.b.first[k]; i <= h->g.b.last[k]; i++) {
      if (h->m->code[i].kind == RM_CALL) {
        return 1;
      }
    }
  }
  return 0;
}

static void rm_const_want(RmHeld *h, int loop, int at) {
  int64_t gain;
  if (rm_objective() == RM_OBJECTIVE_SIZE || !rm_const_unused_saved(h) ||
      (!h->m->once && rm_const_calls(h, loop)) || !rm_const_weigh(h)) {
    return;
  }
  gain = rm_const_gain(h, loop);
  if (gain > h->want_gain) {
    h->want_gain = gain;
    h->want_loop = loop;
    h->want_at = at;
  }
  if (gain > h->shared[loop] && rm_const_leaf(h, loop)) {
    h->shared[loop] = gain;
    if (gain > h->leaf_gain) {
      h->leaf_gain = gain;
      h->leaf_loop = loop;
      h->leaf_at = at;
    }
  }
}

static int rm_const_pays(RmHeld *h, int loop) {
  return rm_objective() == RM_OBJECTIVE_SIZE ||
         rm_pass_skipped("constant-price") || rm_const_gain(h, loop) >= 0;
}

static int rm_const_fresh(RmHeld *h) {
  const RmFunc *m = h->m;
  uint32_t unused = rm_const_unused_saved(h);
  uint32_t kept = rm_pool_mask() & ~rm_caller_saved_mask() & h->written;
  int64_t total = rm_exact_weight(m);
  int64_t together = 0;
  int extra = kept ? 3 : 6;
  int q = 5;
  int l;
  if (h->want_at < 0 || !unused || total < 0) {
    return -1;
  }
  for (l = 0; l < h->g.nloops; l++) {
    together += h->shared[l];
  }
  if (together >= h->want_gain && h->leaf_at >= 0) {
    h->want_gain = together;
    h->want_loop = h->leaf_loop;
    h->want_at = h->leaf_at;
  }
  while (!((unused >> q) & 1u)) {
    q++;
  }
  h->want_gain -= RM_CONST_SAVE_WEIGHT;
  if (h->want_gain <= 0 ||
      !rm_const_group(h, h->want_loop, h->want_at) ||
      !rm_const_register_free(h, h->want_loop, q) ||
      rm_trade_cost(2 * m->count + extra, total - h->want_gain) >=
          rm_trade_cost(2 * m->count, total)) {
    return -1;
  }
  return q;
}

static int rm_const_round(RmFunc *m) {
  RmHeld h;
  int done = 0;
  int loop;
  int i;
  if (!rm_held_build(&h, m)) {
    return 0;
  }
  for (loop = 0; loop < h.g.nloops && !done; loop++) {
    if (h.g.loop_pre[loop] < 0) {
      continue;
    }
    for (i = 0; i < m->count && !done; i++) {
      const RmInst *in = &m->code[i];
      int q;
      if (in->kind != RM_LI || !rm_is_vreg(in->rd) ||
          h.g.number[h.g.b.block_of[i]] < 0 ||
          !rm_cfg_in_loop(&h.g, loop, h.g.b.block_of[i]) ||
          !rm_const_group(&h, loop, i)) {
        continue;
      }
      q = rm_const_register(&h, loop, i);
      if (q > 0 && rm_const_pays(&h, loop)) {
        rm_why_did("constant", rm_why_line(m, i), m->code[i].imm);
        done = rm_const_hoist(&h, loop, i, q);
      } else if (!rm_pass_skipped("saved")) {
        rm_const_want(&h, loop, i);
      }
    }
  }
  if (!done) {
    int q = rm_const_fresh(&h);
    if (q > 0) {
      rm_why_did("constant", rm_why_line(m, h.want_at),
                 m->code[h.want_at].imm);
    } else if (h.want_at >= 0 && h.want_at < m->count) {
      rm_why_declined(rm_const_unused_saved(&h) ? "constant-price"
                                                : "constant-register",
                      rm_why_line(m, h.want_at), m->code[h.want_at].imm);
    }
    done = q > 0 && rm_const_hoist(&h, h.want_loop, h.want_at, q);
  }
  rm_held_free(&h);
  return done;
}

int rm_hold_constants(RmFunc *m, int64_t *saved) {
  int64_t before;
  int64_t after;
  int changed = 0;
  int rounds = 0;
  *saved = 0;
  if (!m->color || rm_pass_skipped("constants")) {
    return 0;
  }
  before = rm_exact_weight(m);
  while (rounds++ < RM_CONST_ROUNDS && !m->failed && rm_const_round(m)) {
    changed = 1;
  }
  if (changed) {
    after = rm_exact_weight(m);
    *saved = before > after && after >= 0 ? before - after : 0;
    rm_pass_changed("constants");
  }
  return changed;
}
