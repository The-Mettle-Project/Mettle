#include "codegen/binary/riscv_core.h"
#include "codegen/binary/riscv_mir_objective.h"
#include "codegen/binary/riscv_mir_opt.h"
#include "codegen/binary/riscv_profile.h"

#include <stdlib.h>
#include <string.h>

#define RM_SINK_LIMIT 8
#define RM_GUARD_LIMIT 6
#define RM_GUARD_MARGIN 96
#define RM_LAYOUT_ROUNDS 64

static int *rm_label_places(const RmFunc *m) {
  int *at = malloc(((size_t)m->nlabel + 1) * sizeof(int));
  int i;
  if (!at) {
    return NULL;
  }
  for (i = 0; i <= m->nlabel; i++) {
    at[i] = -1;
  }
  for (i = 0; i < m->count; i++) {
    if (m->code[i].kind == RM_LABEL) {
      at[m->code[i].obj] = i;
    }
  }
  return at;
}

static int rm_jump_behind(const RmFunc *m, int at) {
  while (at >= 0 && at < m->count && m->code[at].kind == RM_LABEL) {
    at++;
  }
  return at >= 0 && at < m->count && m->code[at].kind == RM_JUMP ? at : -1;
}

static int rm_thread_jumps(RmFunc *m) {
  int *place = rm_label_places(m);
  int changed = 0;
  int i;
  if (!place) {
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    int hops = 0;
    if (in->kind != RM_JUMP && in->kind != RM_BRANCH) {
      continue;
    }
    while (hops++ < 4) {
      int next = rm_jump_behind(m, place[in->obj]);
      if (next < 0 || next == i || m->code[next].obj == in->obj) {
        break;
      }
      in->obj = m->code[next].obj;
      changed = 1;
    }
  }
  free(place);
  return changed;
}

static int rm_ends_function(const RmFunc *m) {
  const RmInst *last = m->count > 0 ? &m->code[m->count - 1] : NULL;
  return last && (last->kind == RM_RET || last->kind == RM_JUMP);
}

static int rm_side_run(const RmFunc *m, int from) {
  int i;
  for (i = from; i < m->count && i - from <= RM_SINK_LIMIT; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_JUMP || in->kind == RM_RET) {
      return i;
    }
    if (in->kind == RM_LABEL || in->kind == RM_BRANCH || in->kind == RM_CALL ||
        in->kind == RM_ENTRY) {
      return -1;
    }
  }
  return -1;
}

static int rm_leaves_loop_at(const RmFunc *m, const RmCfg *g, int branch,
                             int last) {
  int from = g->b.block_of[branch];
  int loop = g->block_loop[from];
  int stays = g->b.label_block[m->code[branch].obj];
  int to;
  if (loop < 0 || stays < 0 || !rm_cfg_in_loop(g, loop, stays)) {
    return 0;
  }
  if (m->code[last].kind == RM_RET) {
    return 1;
  }
  to = g->b.label_block[m->code[last].obj];
  return to >= 0 && !rm_cfg_in_loop(g, loop, to);
}

static int rm_sink_wanted(const RmFunc *m, const RmCfg *g, int at,
                          int *last) {
  const RmInst *br = &m->code[at];
  if (br->kind != RM_BRANCH || (br->flags & RM_F_COPIED_TEST)) {
    return 0;
  }
  *last = rm_side_run(m, at + 1);
  if (*last < 0 || *last + 1 >= m->count ||
      m->code[*last + 1].kind != RM_LABEL ||
      m->code[*last + 1].obj != br->obj) {
    return 0;
  }
  return rm_leaves_loop_at(m, g, at, *last);
}

static int rm_sink_block(RmFunc *m, int at, int last) {
  RmInst *out = malloc(((size_t)m->count + 2) * sizeof(*out));
  RmInst br = m->code[at];
  int label = rm_label(m);
  int n = 0;
  int i;
  if (!out) {
    m->failed = 1;
    return 0;
  }
  for (i = 0; i < at; i++) {
    out[n++] = m->code[i];
  }
  br.op = (unsigned char)rm_invert((RiscvOp)br.op);
  br.obj = label;
  out[n++] = br;
  for (i = last + 1; i < m->count; i++) {
    out[n++] = m->code[i];
  }
  rm_fill(&out[n++], RM_LABEL, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
          label);
  for (i = at + 1; i <= last; i++) {
    out[n++] = m->code[i];
  }
  free(m->code);
  m->code = out;
  m->cap = m->count + 2;
  m->count = n;
  return 1;
}

static int rm_sink_exits(RmFunc *m) {
  int changed = 0;
  int rounds = 0;
  int found = 1;
  while (found && rounds++ < RM_LAYOUT_ROUNDS && !m->failed &&
         rm_ends_function(m)) {
    RmCfg g;
    int i;
    found = 0;
    if (!rm_cfg_build(m, &g)) {
      break;
    }
    for (i = 0; i < m->count && !found; i++) {
      int last = -1;
      if (rm_sink_wanted(m, &g, i, &last)) {
        found = i + 1;
        rm_cfg_free(&g);
        changed |= rm_sink_block(m, i, last);
      }
    }
    if (!found) {
      rm_cfg_free(&g);
    }
  }
  return changed;
}

static int rm_falls_to(const RmFunc *m, int from, int to) {
  int i;
  if (to < from) {
    return 0;
  }
  for (i = from; i < to; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind != RM_LABEL &&
        !(in->kind == RM_MV && rm_is_vreg(in->rd) && rm_is_vreg(in->rs1))) {
      return 0;
    }
  }
  return 1;
}

static int64_t rm_arm_branch_cost(int64_t taken) {
  return 2 * taken *
         (rm_core_cost(RISCV_COST_BRANCH_TAKEN) +
          rm_core_cost(RISCV_COST_BRANCH_MISS));
}

static int rm_arm_pays(const RmFunc *m, const RmCfg *g, const int64_t *freq,
                       const int *place, int at, int last) {
  const RmInst *end = &m->code[last];
  int from = g->b.block_of[at];
  int64_t over = rm_edge_frequency(m, g, freq, from,
                                   g->b.label_block[m->code[at].obj]);
  int64_t into = rm_edge_frequency(m, g, freq, from, g->b.block_of[at + 1]);
  int64_t jump = 0;
  int64_t before;
  int64_t after;
  if (end->kind == RM_JUMP && g->b.block_of[last] >= 0) {
    jump = freq[g->b.block_of[last]] *
           (2 * rm_core_cost(RISCV_COST_BASE) +
            2 * rm_core_cost(RISCV_COST_JUMP));
  }
  before = rm_arm_branch_cost(over) +
           (end->kind == RM_JUMP && rm_falls_to(m, last + 1, place[end->obj])
                ? 0
                : jump);
  after = rm_arm_branch_cost(into) + jump;
  return over > into && after < before;
}

static int rm_arm_wanted(const RmFunc *m, const RmCfg *g, const int64_t *freq,
                         const int *place, int at, int *last) {
  const RmInst *br = &m->code[at];
  int64_t taken;
  int64_t fell;
  if (br->kind != RM_BRANCH || place[br->obj] <= at) {
    return 0;
  }
  *last = place[br->obj] - 1;
  if (m->code[*last].kind != RM_JUMP && m->code[*last].kind != RM_RET) {
    return 0;
  }
  return rm_profile_measured(br, &taken, &fell) &&
         rm_arm_pays(m, g, freq, place, at, *last);
}

static int rm_arm_round(RmFunc *m) {
  RmCfg g;
  int64_t *freq;
  int *place;
  int at = -1;
  int last = -1;
  int i;
  if (!rm_cfg_build(m, &g)) {
    return 0;
  }
  freq = malloc(((size_t)g.b.count + 1) * sizeof(int64_t));
  place = rm_label_places(m);
  if (freq && place) {
    rm_exact_frequencies(m, &g, freq);
    for (i = 0; i < m->count && at < 0; i++) {
      at = rm_arm_wanted(m, &g, freq, place, i, &last) ? i : -1;
    }
  }
  free(place);
  free(freq);
  rm_cfg_free(&g);
  return at >= 0 && rm_sink_block(m, at, last);
}

int rm_place_arms(RmFunc *m) {
  int changed = 0;
  int rounds = 0;
  if (rm_pass_skipped("arms")) {
    return 1;
  }
  while (rounds++ < RM_LAYOUT_ROUNDS && !m->failed && rm_arm_round(m)) {
    changed = 1;
  }
  if (changed) {
    rm_pass_changed("arms");
  }
  return !m->failed;
}

static int rm_exit_label(RmFunc *m, int latch) {
  RmInst label;
  if (latch + 1 < m->count && m->code[latch + 1].kind == RM_LABEL) {
    return m->code[latch + 1].obj;
  }
  rm_fill(&label, RM_LABEL, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
          rm_label(m));
  return rm_insert(m, latch + 1, &label) ? label.obj : -1;
}

static int rm_guard_entry(RmFunc *m, int entry, int test, int latch,
                          int guarded) {
  RmInst guard = m->code[latch];
  int count = latch - test - 1;
  int exit = guarded ? rm_exit_label(m, latch) : 0;
  int k;
  if (exit < 0 || count > RM_GUARD_LIMIT) {
    return 0;
  }
  guard.op = (unsigned char)rm_invert((RiscvOp)guard.op);
  guard.obj = exit;
  guard.imm = 0;
  guard.flags = RM_F_UNLIKELY;
  rm_profile_role(&guard, RP_ROLE_GUARD);
  m->code[entry] = guard;
  if (!guarded) {
    m->code[entry].flags = RM_F_DEAD;
  }
  for (k = 0; k < count; k++) {
    RmInst in = m->code[test + 1 + 2 * k];
    if (!rm_insert(m, entry + k, &in)) {
      return 0;
    }
  }
  rm_compact(m);
  return 1;
}

static long rm_guard_margin(int trips) {
  return trips >= 1 || rm_objective() == RM_OBJECTIVE_SPEED ||
                 rm_profile_active()
             ? 0
             : RM_GUARD_MARGIN;
}

static int rm_guard_decided(RmFunc *t, int at) {
  RmFacts *f = rm_pass_skipped("threads") ? NULL : rm_facts_build(t);
  int d = f ? rm_fact_decide(f, at, -1) : -1;
  rm_facts_free(f);
  if (d == 0) {
    t->code[at].flags |= RM_F_DEAD;
  }
  return d == 0;
}

static void rm_entered_latch(RmFunc *t, int guard, int latch) {
  if (latch < t->count && guard < latch && t->code[latch].kind == RM_BRANCH &&
      t->code[guard].kind == RM_BRANCH &&
      rm_profile_same_key(&t->code[guard], &t->code[latch])) {
    rm_profile_role(&t->code[latch], RP_ROLE_FOLDED);
  }
}

static int64_t rm_rotation_weight(const RmFunc *t) {
  int64_t weight;
  if (rm_profile_active()) {
    return rm_exact_weight(t);
  }
  rm_classic_estimate(1);
  weight = rm_exact_weight(t);
  rm_classic_estimate(0);
  return weight;
}

static int64_t rm_plain_rotation_weight(const RmFunc *t) {
  int64_t weight;
  rm_profile_pause(1);
  weight = rm_rotation_weight(t);
  rm_profile_pause(0);
  return weight;
}

static int rm_rotation_plain_kept(const RmFunc *t, int size, int64_t before,
                                  int64_t after, int64_t plain, int trips) {
  int64_t now;
  long margin;
  if (!rm_profile_active() || plain < 0 || after > before) {
    return 0;
  }
  now = rm_plain_rotation_weight(t);
  rm_profile_pause(1);
  margin = rm_guard_margin(trips);
  rm_profile_pause(0);
  return now >= 0 &&
         rm_trade_cost(t->count, now) + margin < rm_trade_cost(size, plain);
}

static int rm_enter_trial(RmFunc *t, int latch) {
  int entry;
  int test;
  int trips;
  int size = t->count;
  int64_t before = rm_rotation_weight(t);
  int64_t plain = rm_profile_active() ? rm_plain_rotation_weight(t) : -1;
  int64_t after;
  if (before < 0 || !rm_loop_entry(t, latch, &entry, &test, &trips)) {
    return 0;
  }
  rm_profile_role(&t->code[latch],
                  trips >= 1 ? RP_ROLE_FOLDED : RP_ROLE_LATCH);
  if (!rm_guard_entry(t, entry, test, latch, trips < 1)) {
    return 0;
  }
  if (trips < 1 && rm_guard_decided(t, entry + latch - test - 1)) {
    rm_entered_latch(t, entry + latch - test - 1, latch + latch - test - 1);
    trips = 1;
  }
  if ((trips < 1 && rm_objective() == RM_OBJECTIVE_SIZE) || !rm_cleanup(t)) {
    return 0;
  }
  if (trips >= 1 && latch - test == 1) {
    return !t->failed;
  }
  after = rm_rotation_weight(t);
  return after >= 0 && !t->failed &&
         (rm_trade_cost(t->count, after) + rm_guard_margin(trips) <
              rm_trade_cost(size, before) ||
          rm_trial_forced("rotate") ||
          rm_rotation_plain_kept(t, size, before, after, plain, trips));
}

static int rm_enter_at(RmFunc *m, int latch) {
  RmFunc trial;
  int kept = 0;
  int blurred = rm_profile_blurred(m);
  int entered;
  if (!rm_copy(&trial, m)) {
    return 0;
  }
  if (blurred) {
    rm_profile_pause(1);
  }
  entered = rm_enter_trial(&trial, latch);
  if (blurred) {
    rm_profile_pause(0);
  }
  if (entered) {
    RmFunc old = *m;
    *m = trial;
    trial = old;
    kept = 1;
  }
  rm_free(&trial);
  return kept;
}

static int rm_backward(const RmFunc *m, int at) {
  int i;
  for (i = at - 1; i >= 0; i--) {
    if (m->code[i].kind == RM_LABEL && m->code[i].obj == m->code[at].obj) {
      return 1;
    }
  }
  return 0;
}

static int rm_enter_loops(RmFunc *m) {
  int changed = 0;
  int ordinal = 0;
  int tries = 0;
  while (tries++ < RM_LAYOUT_ROUNDS && !m->failed) {
    int seen = 0;
    int latch = -1;
    int i;
    for (i = 0; i < m->count && latch < 0; i++) {
      if (m->code[i].kind == RM_BRANCH && rm_backward(m, i) &&
          seen++ == ordinal) {
        latch = i;
      }
    }
    if (latch < 0) {
      break;
    }
    changed |= rm_enter_at(m, latch);
    ordinal++;
  }
  return changed;
}

static int rm_settle_layout(RmFunc *m) {
  rm_simplify_jumps(m);
  rm_drop_unreachable(m);
  if (!rm_pass_skipped("values") && rm_number_values(m)) {
    rm_propagate_copies(m);
  }
  if (!rm_cleanup(m)) {
    m->failed = 1;
  }
  return 1;
}

static int rm_thread_layout(RmFunc *m) {
  if (rm_pass_skipped("threads") || !rm_thread_branches(m)) {
    return 0;
  }
  rm_pass_changed("threads");
  rm_settle_layout(m);
  rm_thread_jumps(m);
  return 1;
}

int rm_place_blocks(RmFunc *m) {
  int changed = rm_thread_jumps(m);
  if (!rm_pass_skipped("rotate") && rm_enter_loops(m)) {
    rm_pass_changed("rotate");
    changed = 1;
  }
  changed |= rm_thread_layout(m);
  changed |= rm_sink_exits(m);
  if (changed) {
    rm_settle_layout(m);
  }
  return changed;
}
