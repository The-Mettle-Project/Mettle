#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_mir_prog.h"
#include "codegen/binary/riscv_mir_opt.h"
#include "codegen/binary/riscv_core.h"
#include "codegen/binary/riscv_mir_objective.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RM_ROUTINE_MAX 12
#define RM_ROUTINE_LIST 32
#define RM_ROUTINE_JUMPS 3

typedef struct {
  RvProgram *p;
  RmProgram *prog;
  int word;
  int *plain;
  int *need;
} RmSaves;

static int rm_area(int word, int count) {
  return rv_round((count + 1) * word, 16);
}

static int rm_has_tail(const RmFunc *m) {
  int i;
  for (i = 0; i < m->count; i++) {
    if (m->code[i].kind == RM_CALL && (m->code[i].flags & RM_F_TAIL)) {
      return 1;
    }
  }
  return 0;
}

static int rm_scratch_bytes(RvProgram *p, RvFnInfo *info, const RmFunc *m,
                            const RmFrame *fr) {
  RiscvEmit e;
  int bytes = -1;
  riscv_emit_init(&e, p->xlen);
  riscv_emit_set_extensions(&e, riscv_emit_extensions(p->e));
  if (rm_emit(p, info, m, fr, &e, 1) && riscv_emit_finalize(&e)) {
    bytes = (int)e.code_size;
  }
  riscv_emit_free(&e);
  return bytes;
}

static int rm_out_routine_inst(RiscvEmit *e, const RmInst *in) {
  switch ((RiscvOp)in->op) {
  case RISCV_OP_SD:
  case RISCV_OP_SW:
    return riscv_emit_store(e, (RiscvOp)in->op, in->rs2, RISCV_SP, in->imm);
  case RISCV_OP_LD:
  case RISCV_OP_LW:
    return riscv_emit_load(e, (RiscvOp)in->op, in->rd, RISCV_SP, in->imm);
  case RISCV_OP_ADDI:
    return riscv_emit_add_imm(e, RISCV_SP, RISCV_SP, in->imm);
  default:
    return riscv_emit_i(e, RISCV_OP_JALR, RISCV_ZERO, RISCV_RA, 0);
  }
}

static int rm_out_chain(RiscvEmit *e, int word, int count, int area,
                        int restore, const int *labels) {
  RmInst list[RM_ROUTINE_LIST];
  int n = rm_routine_list(word, count, area, restore, list);
  int i;
  for (i = 0; i < n; i++) {
    int entry = count - i;
    if (labels && entry >= 1 && entry <= count &&
        !riscv_bind_label(e, labels[entry])) {
      return 0;
    }
    if (!rm_out_routine_inst(e, &list[i])) {
      return 0;
    }
  }
  return 1;
}

static int rm_routine_bytes(RvProgram *p, int word, int count, int area) {
  RiscvEmit e;
  int bytes = -1;
  riscv_emit_init(&e, p->xlen);
  riscv_emit_set_extensions(&e, riscv_emit_extensions(p->e));
  if (rm_out_chain(&e, word, count, area, 0, NULL) &&
      rm_out_chain(&e, word, count, area, 1, NULL) &&
      riscv_emit_finalize(&e)) {
    bytes = (int)e.code_size;
  }
  riscv_emit_free(&e);
  return bytes;
}

static int rm_eligible(const RmSaves *s, size_t i) {
  const RmPrepared *slot = &s->prog->fns[i];
  return slot->state == RM_PREP_READY && s->need[i] > 0 &&
         !slot->fr.handler && !rm_has_tail(&slot->m);
}

static int64_t rm_routine_jumps(void) {
  return RM_ROUTINE_JUMPS * 1024 *
         (2 * rm_core_cost(RISCV_COST_BASE) +
          2 * rm_core_cost(RISCV_COST_JUMP));
}

static int rm_entered_once(const RvFnInfo *info) {
  return strcmp(info->fn->name, "main") == 0 ||
         strcmp(info->fn->name, "_start") == 0;
}

static int rm_routine_trade(const RvFnInfo *info, int plain, int bytes,
                            int64_t weight) {
  int timed = rm_counts_wanted() ||
              (rm_objective() == RM_OBJECTIVE_SPEED && !rm_entered_once(info));
  return !timed || weight <= 0 || rm_objective() == RM_OBJECTIVE_SIZE ||
         rm_trade_cost(bytes, weight + rm_routine_jumps()) <
             rm_trade_cost(plain, weight);
}

static int rm_routine_pays(const RmSaves *s, size_t i, int bytes) {
  int pays = rm_routine_trade(&s->p->fns[i], s->plain[i], bytes,
                              s->p->fns[i].mir_weight);
  if (rv_fact_wanted(0)) {
    long long v[5];
    v[0] = s->plain[i];
    v[1] = bytes;
    v[2] = (long long)s->p->fns[i].mir_weight;
    v[3] = (long long)rm_routine_jumps();
    v[4] = pays;
    rv_fact(0, RV_FACT_SAVE_TRADE, s->p->fns[i].fn->name, NULL, v, 5, NULL);
  }
  return pays;
}

int rm_routine_predict(RvProgram *p, RvFnInfo *info, const RmFunc *m,
                       const RmFrame *fr, int bytes, int64_t weight) {
  int need = rm_saved_prefix(fr);
  RmFunc t;
  RmFrame alt;
  int routine;
  if (need <= 0 || fr->handler || rm_has_tail(m) ||
      rm_pass_skipped("routines") || !m->color || !rm_copy(&t, m)) {
    return 0;
  }
  t.color = malloc(((size_t)(m->nvreg - RM_VREG0) + 1) * sizeof(int));
  if (!t.color) {
    rm_free(&t);
    return 0;
  }
  memcpy(t.color, m->color, (size_t)(m->nvreg - RM_VREG0) * sizeof(int));
  rm_frame_routine(&t, &alt, p->word, need, rm_area(p->word, need));
  routine = rm_scratch_bytes(p, info, &t, &alt);
  rm_free(&t);
  return routine >= 0 && routine < bytes &&
         rm_routine_trade(info, bytes, routine, weight);
}

int64_t rm_routine_weight(const RmFrame *fr, uint32_t written) {
  int64_t store = 2 * rm_core_cost(RISCV_COST_BASE);
  int64_t load = store + 2 * rm_core_cost(RISCV_COST_LOAD);
  uint32_t saved = fr->saved & written & ~(1u << RISCV_RA);
  int need = rm_saved_prefix(fr);
  int inline_saves = 0;
  int k;
  for (k = 0; k < 32; k++) {
    inline_saves += (int)((saved >> k) & 1u);
  }
  return rm_routine_jumps() +
         (int64_t)(need > inline_saves ? need - inline_saves : 0) *
             (store + load) * 1024;
}

static int rm_routine_gain(RmSaves *s, size_t i, int area) {
  RmPrepared *slot = &s->prog->fns[i];
  RmFrame alt;
  int bytes;
  rm_frame_routine(&slot->m, &alt, s->word, s->need[i], area);
  bytes = rm_scratch_bytes(s->p, &s->p->fns[i], &slot->m, &alt);
  rm_frame_redo(&slot->m, &slot->fr, s->word);
  return bytes >= 0 && bytes < s->plain[i] && rm_routine_pays(s, i, bytes)
             ? s->plain[i] - bytes
             : 0;
}

static int rm_total_gain(RmSaves *s, int count) {
  int area = rm_area(s->word, count);
  int gain = 0;
  size_t i;
  for (i = 0; i < s->prog->count; i++) {
    if (rm_eligible(s, i) && s->need[i] <= count) {
      gain += rm_routine_gain(s, i, area);
    }
  }
  return gain - rm_routine_bytes(s->p, s->word, count, area);
}

static int rm_saves_hold(RvProgram *p, RvFnInfo *info, const RmFrame *fr,
                         int word) {
  RmInst list[RM_ROUTINE_LIST];
  int n = rm_routine_list(word, fr->routine, fr->routine_area, 1, list);
  uint32_t restored = 0;
  int i;
  for (i = 0; i < n; i++) {
    if (list[i].op == RISCV_OP_LD || list[i].op == RISCV_OP_LW) {
      restored |= 1u << list[i].rd;
    }
  }
  if ((fr->saved | (1u << RISCV_RA)) & ~restored) {
    riscv_fail(p->e,
               "'%s': the allocation check failed: the shared restore "
               "routine leaves registers %08x",
               info->fn->name,
               (unsigned)((fr->saved | (1u << RISCV_RA)) & ~restored));
    return 0;
  }
  return 1;
}

static int rm_adopt(RmSaves *s, int count) {
  int area = rm_area(s->word, count);
  size_t i;
  int k;
  int used = 0;
  for (i = 0; i < s->prog->count; i++) {
    RmPrepared *slot = &s->prog->fns[i];
    if (!rm_eligible(s, i) || s->need[i] > count ||
        rm_routine_gain(s, i, area) <= 0) {
      continue;
    }
    rm_frame_routine(&slot->m, &slot->fr, s->word, s->need[i], area);
    rv_fact(s->p->mir_report > 0, RV_FACT_ROUTINE, s->p->fns[i].fn->name,
            NULL, NULL, 0, "riscv-routine %s enters it\n",
            s->p->fns[i].fn->name);
    if (s->p->mir_check && !rm_saves_hold(s->p, &s->p->fns[i], &slot->fr,
                                          s->word)) {
      return 0;
    }
    used = 1;
  }
  if (!used) {
    return 1;
  }
  s->prog->routine_count = count;
  s->prog->routine_area = area;
  for (k = 1; k <= count; k++) {
    s->prog->save_label[k] = riscv_new_label(s->p->e);
    s->prog->restore_label[k] = riscv_new_label(s->p->e);
  }
  return 1;
}

static int rm_best_count(RmSaves *s) {
  int best = 0;
  int best_gain = 0;
  int count;
  for (count = 1; count <= RM_ROUTINE_MAX; count++) {
    size_t i;
    int present = 0;
    for (i = 0; i < s->prog->count; i++) {
      present |= rm_eligible(s, i) && s->need[i] == count;
    }
    if (present) {
      int gain = rm_total_gain(s, count);
      if (gain > best_gain) {
        best_gain = gain;
        best = count;
      }
    }
  }
  return best;
}

int rm_saves_decide(RvProgram *p, RmProgram *prog) {
  RmSaves s;
  size_t i;
  int best;
  int ok = 1;
  s.p = p;
  s.prog = prog;
  s.word = p->word;
  s.plain = calloc(prog->count + 1, sizeof(int));
  s.need = calloc(prog->count + 1, sizeof(int));
  if (!s.plain || !s.need) {
    free(s.plain);
    free(s.need);
    return 0;
  }
  for (i = 0; i < prog->count; i++) {
    RmPrepared *slot = &prog->fns[i];
    if (slot->state == RM_PREP_READY) {
      s.need[i] = rm_saved_prefix(&slot->fr);
      s.plain[i] = rm_scratch_bytes(p, &p->fns[i], &slot->m, &slot->fr);
    }
  }
  best = rm_pass_skipped("routines") ? 0 : rm_best_count(&s);
  if (best > 0) {
    ok = rm_adopt(&s, best);
  }
  {
    long long count = prog->routine_count;
    rv_fact(p->mir_report > 0, RV_FACT_SAVES, NULL, NULL, &count, 1,
            "riscv-saves routine=%d\n", prog->routine_count);
  }
  free(s.plain);
  free(s.need);
  return ok;
}

int rm_saves_emit(RvProgram *p, RmProgram *prog) {
  if (prog->routine_count <= 0) {
    return 1;
  }
  return rm_out_chain(p->e, p->word, prog->routine_count, prog->routine_area,
                      0, prog->save_label) &&
         rm_out_chain(p->e, p->word, prog->routine_count, prog->routine_area,
                      1, prog->restore_label);
}

int rm_shared_label(const RvProgram *p, int restore, int count) {
  RmProgram *prog = rm_program(p);
  if (!prog || count < 1 || count > prog->routine_count) {
    return -1;
  }
  return restore ? prog->restore_label[count] : prog->save_label[count];
}

static int rm_push_wanted(const RvProgram *p, const RmFrame *fr) {
  return (riscv_emit_extensions(p->e) & RISCV_EXT_ZCMP) && fr->frame > 0 &&
         fr->routine == 0 && !fr->handler && (fr->calls || fr->saved);
}

int rm_frame_choose(RvProgram *p, RvFnInfo *info, RmFunc *m, RmFrame *fr) {
  RmFrame push;
  int plain;
  int pushed;
  if (m->handler) {
    return rm_handler_frame(p, info, m, fr);
  }
  if (!rm_push_wanted(p, fr)) {
    return 1;
  }
  plain = rm_scratch_bytes(p, info, m, fr);
  rm_frame_push(m, &push, p->word, rm_saved_prefix(fr));
  pushed = rm_scratch_bytes(p, info, m, &push);
  if (pushed >= 0 && (plain < 0 || pushed < plain)) {
    *fr = push;
  } else {
    rm_frame_layout(m, fr, p->word);
  }
  return 1;
}
