#include "codegen/binary/riscv_mir_opt.h"

#define RM_SETTLE_ROUNDS 6
#define RM_SETTLE_WORK 400000

static int rm_settle_pass(RmFunc *m, const char *name, int (*pass)(RmFunc *)) {
  int changed;
  if (rm_pass_skipped(name)) {
    return 0;
  }
  changed = pass(m);
  if (changed) {
    rm_pass_changed(name);
  }
  return changed;
}

int rm_settle(RmFunc *m) {
  long work = 0;
  int any = 0;
  int round;
  if (rm_pass_skipped("settle")) {
    return 0;
  }
  for (round = 0; round < RM_SETTLE_ROUNDS && !m->failed; round++) {
    int changed = rm_settle_pass(m, "copies", rm_propagate_copies);
    changed |= rm_settle_pass(m, "copies", rm_forward_copies);
    changed |= rm_settle_pass(m, "values", rm_number_values);
    changed |= rm_settle_pass(m, "copies", rm_propagate_copies);
    changed |= rm_settle_pass(m, "hoist", rm_hoist_invariants);
    if (rm_release() && rm_objective() == RM_OBJECTIVE_SPEED) {
      changed |= rm_settle_pass(m, "sums", rm_group_invariant_sums);
    }
    changed |= rm_settle_pass(m, "objects", rm_promote_objects);
    if (!changed) {
      break;
    }
    any = 1;
    if (!rm_cleanup(m)) {
      m->failed = 1;
      break;
    }
    work += m->count;
    if (work > RM_SETTLE_WORK) {
      break;
    }
  }
  return any;
}
