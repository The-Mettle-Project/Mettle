#include "codegen/binary/riscv_mir_opt.h"
#include "codegen/binary/riscv_verify.h"

#include "codegen/binary/riscv_core.h"
#include "common.h"

#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

static MTLC_THREAD_LOCAL int g_rm_objective = RM_OBJECTIVE_BALANCED;

void rm_set_objective(int objective) { g_rm_objective = objective; }

static MTLC_THREAD_LOCAL int g_rm_release = 0;

void rm_set_release(int on) { g_rm_release = on; }

int rm_release(void) { return g_rm_release; }

int rm_objective(void) { return g_rm_objective; }

static MTLC_THREAD_LOCAL int g_rm_rival = 0;

void rm_set_rival(int on) { g_rm_rival = on; }

int rm_rival(void) { return g_rm_rival; }

static MTLC_THREAD_LOCAL int g_rm_core = RISCV_CORE_GENERIC;
static const long g_rm_core_costs[RISCV_CORE_COUNT][RISCV_COST_COUNT] =
    RISCV_CORE_COSTS;

void rm_set_core(int core) { g_rm_core = core; }

int rm_core(void) { return g_rm_core; }

int rm_core_from_name(const char *name) {
  const char *const names[RISCV_CORE_COUNT] = RISCV_CORE_NAMES;
  int k;
  for (k = 0; name && k < RISCV_CORE_COUNT; k++) {
    if (strcmp(name, names[k]) == 0) {
      return k;
    }
  }
  return -1;
}

long rm_core_cost(int which) { return g_rm_core_costs[g_rm_core][which]; }

int rm_objective_from_name(const char *name) {
  if (!name || strcmp(name, "balanced") == 0) {
    return RM_OBJECTIVE_BALANCED;
  }
  if (strcmp(name, "size") == 0) {
    return RM_OBJECTIVE_SIZE;
  }
  return strcmp(name, "speed") == 0 ? RM_OBJECTIVE_SPEED : -1;
}

static long rm_log2_scaled(uint64_t x) {
  long whole = 0;
  long fraction = 0;
  uint64_t y;
  int bit;
  if (x == 0) {
    return 0;
  }
  while ((x >> whole) > 1) {
    whole++;
  }
  y = whole > 31 ? x >> (whole - 31) : x << (31 - whole);
  for (bit = 0; bit < 12; bit++) {
    y = (y * y) >> 31;
    fraction <<= 1;
    if (y >> 32) {
      y >>= 1;
      fraction |= 1;
    }
  }
  return whole * 4096 + fraction;
}

long rm_objective_cost(int bytes, int64_t weight) {
  long size = rm_log2_scaled(bytes > 0 ? (uint64_t)bytes : 1);
  long time = rm_log2_scaled(weight > 0 ? (uint64_t)weight : 1);
  switch (g_rm_objective) {
  case RM_OBJECTIVE_SIZE:
    return bytes;
  case RM_OBJECTIVE_SPEED:
    return time;
  default:
    return size + time;
  }
}

static int rm_listed(const char *list, const char *name) {
  size_t n = strlen(name);
  while (list && *list) {
    if (strncmp(list, name, n) == 0 && (list[n] == ',' || list[n] == '\0')) {
      return 1;
    }
    list = strchr(list, ',');
    list = list ? list + 1 : NULL;
  }
  return 0;
}

int rm_pass_skipped(const char *name) {
  return rm_listed(getenv("METTLE_RISCV_SKIP"), name);
}

int rm_trial_forced(const char *name) {
  return rm_listed(getenv("METTLE_RISCV_FORCE"), name);
}

void rm_pass_changed(const char *name) {
  if (mettle_env_flag("METTLE_RISCV_TRACE")) {
    fprintf(stderr, "riscv-pass %s\n", name);
  }
}

int rm_work(RmFunc *m, int64_t units) {
  m->work += units;
  if (m->work_limit > 0 && m->work > m->work_limit) {
    m->exhausted = 1;
  }
  return !m->exhausted;
}

static void rm_work_open(RmFunc *m) {
  RmCfg g;
  m->work = 0;
  m->exhausted = 0;
  m->work_limit = RM_WORK_BASE + (int64_t)RM_WORK_PER_INSTRUCTION * m->count;
  m->loops = 1;
  if (rm_cfg_build(m, &g)) {
    m->loops = g.nloops;
    rm_cfg_free(&g);
  }
}

static MTLC_THREAD_LOCAL clock_t g_rm_clock = 0;
static MTLC_THREAD_LOCAL double g_rm_pass_ticks = 0;
static MTLC_THREAD_LOCAL double g_rm_allocation_ticks = 0;
static MTLC_THREAD_LOCAL double g_rm_improve_ticks = 0;

static int rm_timing(void) { return mettle_env_flag("METTLE_RISCV_TIMES"); }

void rm_time_allocation(int finished) {
  if (!rm_timing()) {
    return;
  }
  if (finished) {
    g_rm_allocation_ticks += (double)(clock() - g_rm_clock);
    fprintf(stderr,
            "riscv-times passes=%.0fms allocation=%.0fms improve=%.0fms\n",
            g_rm_pass_ticks * 1000.0 / CLOCKS_PER_SEC,
            g_rm_allocation_ticks * 1000.0 / CLOCKS_PER_SEC,
            g_rm_improve_ticks * 1000.0 / CLOCKS_PER_SEC);
  } else {
    g_rm_clock = clock();
  }
}

static void rm_time_function(int instructions) {
  fprintf(stderr, "riscv-times next function: %d instructions\n",
          instructions);
  g_rm_pass_ticks = 0;
  g_rm_allocation_ticks = 0;
  g_rm_improve_ticks = 0;
}

const RmFunc *rm_prepare(const RmFunc *base, RmStrategy *st, RmFunc *prepared,
                        int *ready) {
  int t = st->graph ? 2 : st->thrifty != 0;
  clock_t started = 0;
  if (rm_timing() && !ready[0] && !ready[1]) {
    rm_time_function(base->count);
  }
  if (t == 1 && ready[0] > 0 && prepared[0].loops == 0) {
    return NULL;
  }
  if (!ready[t]) {
    started = rm_timing() ? clock() : 0;
    ready[t] = rm_copy(&prepared[t], base) && rm_optimize(&prepared[t], st)
                   ? 1
                   : -1;
    if (rm_timing()) {
      g_rm_pass_ticks += (double)(clock() - started);
    }
    if (t == 2 && ready[2] > 0 && ready[0] > 0 &&
        rm_graph_same(&prepared[2], &prepared[0])) {
      ready[2] = -1;
    }
  }
  st->prepared = 1;
  return ready[t] > 0 ? &prepared[t] : NULL;
}

static int rm_run(RmFunc *m, const char *name, int (*pass)(RmFunc *)) {
  int changed;
  if (m->exhausted || rm_pass_skipped(name)) {
    return 0;
  }
  changed = pass(m);
  if (changed) {
    rm_pass_changed(name);
    rm_verify(m, name, RM_V_DEFS);
  }
  return changed;
}

static int rm_divisions(RmFunc *m) {
  int changed = rm_divide_by_constants(m);
  changed |= rm_reuse_quotients(m);
  changed |= rm_reuse_divisions(m);
  return changed;
}

static int rm_copies(RmFunc *m) {
  int changed = rm_propagate_copies(m);
  changed |= rm_forward_copies(m);
  return changed;
}

static int rm_value_round(RmFunc *m) {
  int changed = rm_run(m, "copies", rm_copies);
  changed |= rm_run(m, "values", rm_number_values);
  changed |= rm_run(m, "copies", rm_propagate_copies);
  changed |= rm_run(m, "knownbits", rm_fold_known_bits);
  changed |= rm_run(m, "hoist", rm_hoist_invariants);
  return changed;
}

int rm_finish_passes(RmFunc *m) {
  int changed;
  if (rm_run(m, "flags", rm_fold_flag_branches) && !rm_cleanup(m)) {
    return 0;
  }
  if (rm_run(m, "branches", rm_convert_branches) && !rm_cleanup(m)) {
    return 0;
  }
  if (rm_run(m, "spans", rm_fuse_ranges) && !rm_cleanup(m)) {
    return 0;
  }
  changed = rm_run(m, "zeroing", rm_drop_dead_zeroing);
  changed |= rm_run(m, "fills", rm_widen_fills);
  if (changed && !rm_cleanup(m)) {
    return 0;
  }
  if (rm_run(m, "tails", rm_duplicate_tails)) {
    rm_simplify_jumps(m);
  }
  rm_settle(m);
  return !m->failed;
}

static int rm_early_passes(RmFunc *m) {
  int round;
  if (rm_run(m, "objects", rm_promote_objects) && !rm_cleanup(m)) {
    return 0;
  }
  if (m->xlen != 64 && m->xlen != 32) {
    return 1;
  }
  rm_work_open(m);
  if (rm_run(m, "divide", rm_divisions) && !rm_cleanup(m)) {
    return 0;
  }
  if (rm_run(m, "multiply", rm_multiply_by_constants) && !rm_cleanup(m)) {
    return 0;
  }
  if (rm_release() && rm_run(m, "reassociate", rm_reassociate_addresses) &&
      !rm_cleanup(m)) {
    return 0;
  }
  for (round = 0; round < 3 && rm_value_round(m); round++) {
    if (m->failed || !rm_cleanup(m)) {
      return 0;
    }
  }
  return !m->failed;
}

int rm_count_form(RmFunc *m) {
  m->thrifty = 0;
  if (!rm_zero_undefined(m) || !rm_rotate_loops(m) || !rm_cleanup(m) ||
      !rm_early_passes(m)) {
    return 0;
  }
  rm_merge_all_steps(m);
  return !m->failed;
}

static int rm_improve_passes(RmFunc *m) {
  if (!rm_early_passes(m)) {
    return 0;
  }
  if (m->xlen != 64 && m->xlen != 32) {
    return 1;
  }
  if (rm_run(m, "shifts", rm_sink_shifts)) {
    rm_run(m, "values", rm_number_values);
    rm_run(m, "copies", rm_propagate_copies);
    if (m->failed || !rm_cleanup(m)) {
      return 0;
    }
  }
  if (rm_run(m, "counters", rm_reduce_strength)) {
    rm_run(m, "values", rm_number_values);
    rm_run(m, "copies", rm_propagate_copies);
    rm_run(m, "hoist", rm_hoist_invariants);
    if (m->failed || !rm_cleanup(m)) {
      return 0;
    }
  }
  rm_settle(m);
  if (rm_run(m, "promote", rm_promote_memory) &&
      (m->failed || !rm_cleanup(m))) {
    return 0;
  }
  if (rm_run(m, "loads", rm_hoist_loads) && (m->failed || !rm_cleanup(m))) {
    return 0;
  }
  if (rm_run(m, "crc", rm_crc_tables) && (m->failed || !rm_cleanup(m))) {
    return 0;
  }
  if (rm_run(m, "unroll", rm_unroll_loops) && m->failed) {
    return 0;
  }
  if (rm_run(m, "offset-branches", rm_drop_offset_branches) &&
      (m->failed || !rm_cleanup(m))) {
    return 0;
  }
  if (rm_run(m, "loads", rm_hoist_loads) && (m->failed || !rm_cleanup(m))) {
    return 0;
  }
  if (rm_run(m, "states", rm_thread_states)) {
    rm_run(m, "values", rm_number_values);
    rm_run(m, "copies", rm_propagate_copies);
    rm_run(m, "hoist", rm_hoist_invariants);
    if (m->failed || !rm_cleanup(m)) {
      return 0;
    }
  }
  return rm_finish_passes(m);
}

int rm_improve(RmFunc *m) {
  clock_t started = rm_timing() ? clock() : 0;
  int ok = rm_improve_passes(m);
  if (rm_timing()) {
    g_rm_improve_ticks += (double)(clock() - started);
    fprintf(stderr, "riscv-times work=%lld limit=%lld exhausted=%d\n",
            (long long)m->work, (long long)m->work_limit, m->exhausted);
  }
  return ok;
}
