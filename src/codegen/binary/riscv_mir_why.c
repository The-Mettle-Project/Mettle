#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_mir.h"
#include "codegen/binary/riscv_mir_objective.h"
#include "codegen/binary/riscv_mir_opt.h"

int rm_why_on(void) { return rv_fact_wanted(0); }

int rm_why_line(const RmFunc *m, int at) {
  return at >= 0 && at < m->count && m->code[at].src
             ? (int)m->code[at].src->line
             : 0;
}

static int rm_why_bytes(const RmFunc *m) {
  int objective = rm_objective();
  int bytes;
  rm_set_objective(RM_OBJECTIVE_BALANCED);
  bytes = rm_estimated_bytes(m);
  rm_set_objective(objective);
  return bytes;
}

static int rm_why_speed(const RmFunc *before, const RmFunc *after,
                        int64_t wb, int64_t wa, long margin) {
  int objective = rm_objective();
  long cb;
  long ca;
  rm_set_objective(RM_OBJECTIVE_SPEED);
  cb = rm_trade_cost(rm_estimated_bytes(before), wb);
  ca = rm_trade_cost(rm_estimated_bytes(after), wa);
  rm_set_objective(objective);
  return margin >= 0 && wa < wb && ca + margin < cb;
}

void rm_why_trade(const char *what, int line, const RmFunc *before,
                  const RmFunc *after, int taken, long margin) {
  long long v[8];
  int64_t wb;
  int64_t wa;
  if (!rm_why_on() || !before || !after) {
    return;
  }
  wb = rm_exact_weight(before);
  wa = rm_exact_weight(after);
  if (wb < 0 || wa < 0) {
    return;
  }
  v[0] = line;
  v[1] = rm_why_bytes(before);
  v[2] = rm_why_bytes(after);
  v[3] = wb;
  v[4] = wa;
  v[5] = taken;
  v[6] = rm_why_speed(before, after, wb, wa, margin);
  v[7] = rm_objective();
  rv_fact(0, RV_FACT_TRADE, NULL, what, v, 8, NULL);
}

void rm_why_did(const char *what, int line, long long amount) {
  long long v[2];
  if (!rm_why_on()) {
    return;
  }
  v[0] = line;
  v[1] = amount;
  rv_fact(0, RV_FACT_DID, NULL, what, v, 2, NULL);
}

void rm_why_declined(const char *what, int line, long long amount) {
  long long v[2];
  if (!rm_why_on()) {
    return;
  }
  v[0] = line;
  v[1] = amount;
  rv_fact(0, RV_FACT_DECLINED, NULL, what, v, 2, NULL);
}
