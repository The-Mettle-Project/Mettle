#include "codegen/binary/riscv_image.h"

#include <stdlib.h>
#include <string.h>

#define RV_FRAME_MILLICODE 64

typedef struct {
  RvDwarfStep now;
  RvDwarfStep body;
  int known;
  int s0_known;
  int64_t s0_depth;
  unsigned char kind[32];
  int64_t value[32];
  int interrupt;
  size_t first;
  size_t count;
  RvDwarfStep *seen;
  unsigned char *has;
} RvFrameScan;

typedef struct {
  RvDwarfStep *steps;
  size_t count;
  size_t cap;
} RvFrameSteps;

static int rv_frame_callee_saved(int reg) {
  return reg == RISCV_RA || reg == RISCV_S0 || reg == RISCV_S0 + 1 ||
         (reg >= 18 && reg <= 27) || reg == 32 + 8 || reg == 32 + 9 ||
         (reg >= 32 + 18 && reg <= 32 + 27);
}

static int rv_frame_saved(const RvDwarfStep *s, int reg) {
  int k;
  for (k = 0; k < s->count; k++) {
    if (s->reg[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static void rv_frame_save(RvFrameScan *f, int reg, int64_t slot) {
  if (rv_frame_saved(&f->now, reg) || f->now.count >= RV_DWARF_MAX_SAVES ||
      (!f->interrupt && !rv_frame_callee_saved(reg)) || reg == RISCV_SP ||
      reg == 0) {
    return;
  }
  f->now.reg[f->now.count] = reg;
  f->now.slot[f->now.count++] = slot;
}

static void rv_frame_depth(RvFrameScan *f, int64_t depth) {
  f->now.cfa = depth;
  if (depth == 0) {
    f->now.count = 0;
  }
}

static void rv_frame_push(RvFrameScan *f, const RiscvInst *in, int word) {
  int rlist = in->rd;
  int n = rlist == 15 ? 13 : rlist - 3;
  int64_t top = f->now.cfa;
  int j;
  for (j = 0; j < n; j++) {
    int reg = j == 0 ? RISCV_RA : j <= 2 ? RISCV_S0 + j - 1 : 18 + j - 3;
    rv_frame_save(f, reg, -top - (int64_t)(n - j) * word);
  }
  rv_frame_depth(f, top - in->imm);
}

static int rv_frame_store_reg(const RiscvInst *in) {
  switch (in->op) {
  case RISCV_OP_SW:
  case RISCV_OP_SD:
    return in->rs2;
  case RISCV_OP_FSW:
  case RISCV_OP_FSD:
    return 32 + in->rs2;
  default:
    return -1;
  }
}

static int rv_frame_terminates(const RiscvItem *it) {
  if (it->kind == RISCV_ITEM_JUMP) {
    return it->inst.rd == RISCV_ZERO;
  }
  if (it->kind != RISCV_ITEM_INST) {
    return 0;
  }
  return (it->inst.op == RISCV_OP_JALR && it->inst.rd == RISCV_ZERO) ||
         it->inst.op == RISCV_OP_CM_POPRET ||
         it->inst.op == RISCV_OP_CM_POPRETZ ||
         riscv_op_is_trap_return(it->inst.op);
}

static int rv_frame_reg(const RvFrameScan *f, int reg, int64_t *value) {
  if (reg == RISCV_SP) {
    *value = f->now.cfa;
    return 2;
  }
  if (reg == RISCV_S0 && f->s0_known) {
    *value = f->s0_depth;
    return 2;
  }
  if (reg == RISCV_ZERO) {
    *value = 0;
    return 1;
  }
  if (reg <= 0 || reg >= 32 || reg == RISCV_S0) {
    return 0;
  }
  *value = f->value[reg];
  return f->kind[reg];
}

static int rv_frame_add(const RvFrameScan *f, const RiscvInst *in,
                        int64_t *value) {
  int64_t a;
  int64_t b;
  int ka = rv_frame_reg(f, in->rs1, &a);
  int kb = rv_frame_reg(f, in->rs2, &b);
  if (ka == 2 && kb == 1) {
    *value = a - b;
    return 2;
  }
  if (ka == 1 && kb == 2) {
    *value = b - a;
    return 2;
  }
  if (ka == 1 && kb == 1) {
    *value = a + b;
    return 1;
  }
  return 0;
}

static int rv_frame_compute(const RvFrameScan *f, const RiscvInst *in,
                            int64_t *value) {
  int64_t a;
  int k;
  switch (in->op) {
  case RISCV_OP_LUI:
    *value = (int64_t)(int32_t)((uint32_t)in->imm << 12);
    return 1;
  case RISCV_OP_ADDI:
  case RISCV_OP_ADDIW:
    k = rv_frame_reg(f, in->rs1, &a);
    if (k == 2 && in->op == RISCV_OP_ADDI) {
      *value = a - in->imm;
      return 2;
    }
    if (k == 1) {
      *value = a + in->imm;
      *value = in->op == RISCV_OP_ADDIW ? (int64_t)(int32_t)*value : *value;
      return 1;
    }
    return 0;
  case RISCV_OP_ADD:
    return rv_frame_add(f, in, value);
  default:
    return 0;
  }
}

static void rv_frame_sp(RvFrameScan *f, const RiscvInst *in) {
  int64_t depth;
  if (rv_frame_compute(f, in, &depth) == 2) {
    rv_frame_depth(f, depth);
  } else {
    f->known = 0;
  }
}

static void rv_frame_forget(RvFrameScan *f) {
  memset(f->kind, 0, sizeof(f->kind));
}

static void rv_frame_inst(RvFrameScan *f, const RiscvInst *in, int word) {
  int reg = rv_frame_store_reg(in);
  if (in->op == RISCV_OP_CM_PUSH) {
    rv_frame_push(f, in, word);
  } else if (in->op == RISCV_OP_CM_POP || in->op == RISCV_OP_CM_POPRET ||
             in->op == RISCV_OP_CM_POPRETZ) {
    rv_frame_depth(f, f->now.cfa - in->imm);
  } else if (reg >= 0 && in->rs1 == RISCV_SP) {
    rv_frame_save(f, reg, in->imm - f->now.cfa);
  } else if (reg >= 0 && in->rs1 > 0 && in->rs1 < 32 &&
             in->rs1 != RISCV_S0 && f->kind[in->rs1] == 2) {
    rv_frame_save(f, reg, in->imm - f->value[in->rs1]);
  } else if (in->rd == RISCV_SP && reg < 0) {
    rv_frame_sp(f, in);
  } else if (in->rd == RISCV_S0 && reg < 0) {
    int64_t depth;
    f->s0_known = rv_frame_compute(f, in, &depth) == 2;
    f->s0_depth = depth;
  } else if (reg < 0 && in->rd > 0 && in->rd < 32 &&
             !riscv_op_freg(in->op, RISCV_F_RD)) {
    int64_t value = 0;
    f->kind[in->rd] = (unsigned char)rv_frame_compute(f, in, &value);
    f->value[in->rd] = value;
  }
}

static void rv_frame_millicode(RvFrameScan *f, const RiscvEmit *e,
                               const RiscvItem *call, int word) {
  size_t k;
  size_t stop;
  if (call->label < 0 || call->label >= e->label_count) {
    f->known = 0;
    return;
  }
  k = e->label_item[call->label];
  stop = k + RV_FRAME_MILLICODE;
  for (; k < e->item_count && k < stop; k++) {
    const RiscvItem *it = &e->items[k];
    if (it->kind != RISCV_ITEM_INST) {
      continue;
    }
    if (it->inst.op == RISCV_OP_JALR && it->inst.rs1 == call->inst.rd) {
      return;
    }
    rv_frame_inst(f, &it->inst, word);
  }
  f->known = 0;
}

static int rv_frame_saver(const RiscvEmit *e, int label, int word,
                          RvFrameScan *f) {
  size_t k;
  size_t stop;
  if (label < 0 || label >= e->label_count) {
    return 0;
  }
  k = e->label_item[label];
  stop = k + RV_FRAME_MILLICODE;
  for (; k < e->item_count && k < stop; k++) {
    const RiscvItem *it = &e->items[k];
    if (it->kind == RISCV_ITEM_LABEL) {
      continue;
    }
    if (it->kind != RISCV_ITEM_INST) {
      return 0;
    }
    if (it->inst.op == RISCV_OP_JALR && it->inst.rd == RISCV_ZERO &&
        it->inst.rs1 == RISCV_RA) {
      return 1;
    }
    if (rv_frame_store_reg(&it->inst) < 0 || it->inst.rs1 != RISCV_SP) {
      return 0;
    }
    if (f) {
      rv_frame_inst(f, &it->inst, word);
    }
  }
  return 0;
}

static int rv_frame_note(RvFrameSteps *s, const RvDwarfStep *step,
                         uint64_t at) {
  RvDwarfStep *last = s->count ? &s->steps[s->count - 1] : NULL;
  if (!last && step->cfa == 0 && step->count == 0) {
    return 1;
  }
  if (last && last->cfa == step->cfa && last->count == step->count &&
      memcmp(last->reg, step->reg, sizeof(int) * (size_t)step->count) == 0 &&
      memcmp(last->slot, step->slot,
             sizeof(int64_t) * (size_t)step->count) == 0) {
    return 1;
  }
  if (last && last->at == at) {
    *last = *step;
    last->at = at;
    return 1;
  }
  if (s->count == s->cap) {
    size_t cap = s->cap ? s->cap * 2 : 8;
    RvDwarfStep *grown = realloc(s->steps, cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    s->steps = grown;
    s->cap = cap;
  }
  s->steps[s->count] = *step;
  s->steps[s->count++].at = at;
  return 1;
}

static void rv_frame_mark(RvFrameScan *f, const RiscvEmit *e, int label) {
  size_t at;
  if (label < 0 || label >= e->label_count) {
    return;
  }
  at = e->label_item[label];
  if (at >= f->first && at - f->first < f->count && !f->has[at - f->first]) {
    f->has[at - f->first] = 1;
    f->seen[at - f->first] = f->now;
  }
}

static void rv_frame_resume(RvFrameScan *f, size_t k) {
  rv_frame_forget(f);
  if (k >= f->first && k - f->first < f->count && f->has[k - f->first]) {
    f->now = f->seen[k - f->first];
  } else {
    f->now = f->body;
  }
}

static int rv_frame_item(RvFrameScan *f, RvFrameSteps *s, const RiscvEmit *e,
                         size_t k, uint64_t code, uint64_t end, int word) {
  const RiscvItem *it = &e->items[k];
  uint64_t next = code + it->offset + it->size;
  if (it->kind == RISCV_ITEM_BRANCH || it->kind == RISCV_ITEM_JUMP ||
      it->kind == RISCV_ITEM_CALL) {
    rv_frame_mark(f, e, it->label);
  }
  if (it->kind != RISCV_ITEM_INST) {
    rv_frame_forget(f);
  }
  if (it->kind == RISCV_ITEM_INST) {
    rv_frame_inst(f, &it->inst, word);
  } else if (it->kind == RISCV_ITEM_JUMP && it->inst.rd != RISCV_ZERO &&
             it->inst.rd != RISCV_RA) {
    rv_frame_millicode(f, e, it, word);
  } else if (it->kind == RISCV_ITEM_CALL &&
             rv_frame_saver(e, it->label, word, NULL)) {
    rv_frame_saver(e, it->label, word, f);
  }
  if (f->now.cfa >= f->body.cfa) {
    f->body = f->now;
  }
  if (rv_frame_terminates(it)) {
    rv_frame_resume(f, k + 1);
  }
  return !f->known || next >= end || rv_frame_note(s, &f->now, next);
}

int rv_image_frame_steps(const RvImageContext *c, const RvFnInfo *info,
                         uint64_t code, RvDwarfFunction *fn) {
  const RiscvEmit *e = c->p->e;
  RvFrameScan f;
  RvFrameSteps s;
  size_t k = e->label_item[info->label];
  int word = c->p->xlen / 8;
  int ok = 1;
  memset(&f, 0, sizeof(f));
  memset(&s, 0, sizeof(s));
  f.first = k;
  while (k + f.count < e->item_count &&
         code + e->items[k + f.count].offset < fn->end) {
    f.count++;
  }
  f.seen = calloc(f.count + 1, sizeof(*f.seen));
  f.has = calloc(f.count + 1, 1);
  f.known = f.seen && f.has;
  ok = f.known;
  f.interrupt = info->fn->is_interrupt;
  fn->interrupt = f.interrupt;
  for (; ok && f.known && k < e->item_count &&
         code + e->items[k].offset < fn->end;
       k++) {
    ok = rv_frame_item(&f, &s, e, k, code, fn->end, word);
  }
  free(f.seen);
  free(f.has);
  if (!ok) {
    free(s.steps);
    return 0;
  }
  fn->steps = s.steps;
  fn->step_count = s.count;
  return 1;
}
