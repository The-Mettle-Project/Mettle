#include "codegen/binary/riscv_ir_internal.h"
#include "codegen/binary/riscv_mir_objective.h"

#include <stdio.h>
#include <string.h>

typedef struct {
  RiscvEmit *e;
  int word;
  RiscvOp load;
  RiscvOp store;
} RvBlock;

static RvBlock rv_block(RvProgram *p) {
  RvBlock b;
  b.e = p->e;
  b.word = p->word;
  b.load = p->word == 8 ? RISCV_OP_LD : RISCV_OP_LW;
  b.store = p->word == 8 ? RISCV_OP_SD : RISCV_OP_SW;
  return b;
}

static int rv_block_ret(RiscvEmit *e) {
  return riscv_emit_i(e, RISCV_OP_JALR, RISCV_ZERO, RISCV_RA, 0);
}

static int rv_block_step(const RvBlock *b, int copy, int bytes) {
  return riscv_emit_i(b->e, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, bytes) &&
         (!copy ||
          riscv_emit_i(b->e, RISCV_OP_ADDI, RISCV_A1, RISCV_A1, bytes)) &&
         riscv_emit_i(b->e, RISCV_OP_ADDI, RISCV_A2, RISCV_A2, -bytes);
}

static int rv_block_units(const RvBlock *b, int copy, int count, int unit) {
  RiscvOp load = unit == 1 ? RISCV_OP_LBU : b->load;
  RiscvOp store = unit == 1 ? RISCV_OP_SB : b->store;
  int k;
  for (k = 0; k < count; k++) {
    if (copy &&
        !riscv_emit_load(b->e, load, RISCV_T2, RISCV_A1, (int64_t)k * unit)) {
      return 0;
    }
    if (!riscv_emit_store(b->e, store, copy ? RISCV_T2 : RISCV_A1, RISCV_A0,
                          (int64_t)k * unit)) {
      return 0;
    }
  }
  return 1;
}

static int rv_block_loop(const RvBlock *b, int copy, int count, int unit,
                         int after) {
  int loop = riscv_new_label(b->e);
  return riscv_emit_load_imm(b->e, RISCV_T1, (int64_t)count * unit) &&
         (after < 0 ||
          riscv_emit_branch(b->e, RISCV_OP_BLTU, RISCV_A2, RISCV_T1, after)) &&
         riscv_bind_label(b->e, loop) &&
         rv_block_units(b, copy, count, unit) &&
         rv_block_step(b, copy, count * unit) &&
         riscv_emit_branch(b->e, RISCV_OP_BGEU, RISCV_A2, RISCV_T1, loop);
}

static int rv_block_head(const RvBlock *b, int copy, int words) {
  int head = riscv_new_label(b->e);
  return riscv_bind_label(b->e, head) &&
         riscv_emit_i(b->e, RISCV_OP_ANDI, RISCV_T1, RISCV_A0, b->word - 1) &&
         riscv_emit_branch(b->e, RISCV_OP_BEQ, RISCV_T1, RISCV_ZERO, words) &&
         rv_block_units(b, copy, 1, 1) && rv_block_step(b, copy, 1) &&
         riscv_emit_jump(b->e, head);
}

static int rv_block_tail(const RvBlock *b, int copy, int tail) {
  int loop = riscv_new_label(b->e);
  int done = riscv_new_label(b->e);
  return riscv_bind_label(b->e, tail) &&
         riscv_emit_branch(b->e, RISCV_OP_BEQ, RISCV_A2, RISCV_ZERO, done) &&
         riscv_bind_label(b->e, loop) && rv_block_units(b, copy, 1, 1) &&
         rv_block_step(b, copy, 1) &&
         riscv_emit_branch(b->e, RISCV_OP_BNE, RISCV_A2, RISCV_ZERO, loop) &&
         riscv_bind_label(b->e, done) && rv_block_ret(b->e);
}

static int rv_block_body(const RvBlock *b, int copy, int tail) {
  int words = riscv_new_label(b->e);
  int single = riscv_new_label(b->e);
  int speed = rm_objective() == RM_OBJECTIVE_SPEED;
  return rv_block_head(b, copy, words) && riscv_bind_label(b->e, words) &&
         (!speed || rv_block_loop(b, copy, 4, b->word, single)) &&
         riscv_bind_label(b->e, single) &&
         rv_block_loop(b, copy, 1, b->word, speed ? tail : -1) &&
         rv_block_tail(b, copy, tail);
}

static int rv_emit_copy(RvProgram *p) {
  RvBlock b = rv_block(p);
  int tail = riscv_new_label(b.e);
  return riscv_bind_label(b.e, p->copy.label) &&
         riscv_emit_load_imm(b.e, RISCV_T1, 2 * b.word) &&
         riscv_emit_branch(b.e, RISCV_OP_BLTU, RISCV_A2, RISCV_T1, tail) &&
         riscv_emit_r(b.e, RISCV_OP_XOR, RISCV_T1, RISCV_A0, RISCV_A1) &&
         riscv_emit_i(b.e, RISCV_OP_ANDI, RISCV_T1, RISCV_T1, b.word - 1) &&
         riscv_emit_branch(b.e, RISCV_OP_BNE, RISCV_T1, RISCV_ZERO, tail) &&
         rv_block_body(&b, 1, tail);
}

static int rv_block_spread(const RvBlock *b) {
  int shift;
  if (!riscv_emit_i(b->e, RISCV_OP_ANDI, RISCV_A1, RISCV_A1, 255)) {
    return 0;
  }
  for (shift = 8; shift < b->word * 8; shift *= 2) {
    if (!riscv_emit_i(b->e, RISCV_OP_SLLI, RISCV_T2, RISCV_A1, shift) ||
        !riscv_emit_r(b->e, RISCV_OP_OR, RISCV_A1, RISCV_A1, RISCV_T2)) {
      return 0;
    }
  }
  return 1;
}

static int rv_emit_fill(RvProgram *p) {
  RvBlock b = rv_block(p);
  int tail = riscv_new_label(b.e);
  return riscv_bind_label(b.e, p->fill.label) &&
         riscv_emit_load_imm(b.e, RISCV_T1, 2 * b.word) &&
         riscv_emit_branch(b.e, RISCV_OP_BLTU, RISCV_A2, RISCV_T1, tail) &&
         rv_block_spread(&b) && rv_block_body(&b, 0, tail);
}

static int rv_emit_move(RvProgram *p) {
  RiscvEmit *e = p->e;
  int loop = riscv_new_label(e);
  int done = riscv_new_label(e);
  if (p->copy.label < 0) {
    p->copy.label = riscv_new_label(e);
  }
  p->copy.used = 1;
  return riscv_bind_label(e, p->move.label) &&
         riscv_emit_r(e, RISCV_OP_SUB, RISCV_T1, RISCV_A0, RISCV_A1) &&
         riscv_emit_branch(e, RISCV_OP_BGEU, RISCV_T1, RISCV_A2,
                           p->copy.label) &&
         riscv_emit_r(e, RISCV_OP_ADD, RISCV_A0, RISCV_A0, RISCV_A2) &&
         riscv_emit_r(e, RISCV_OP_ADD, RISCV_A1, RISCV_A1, RISCV_A2) &&
         riscv_bind_label(e, loop) &&
         riscv_emit_branch(e, RISCV_OP_BEQ, RISCV_A2, RISCV_ZERO, done) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, -1) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A1, RISCV_A1, -1) &&
         riscv_emit_load(e, RISCV_OP_LBU, RISCV_T2, RISCV_A1, 0) &&
         riscv_emit_store(e, RISCV_OP_SB, RISCV_T2, RISCV_A0, 0) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A2, RISCV_A2, -1) &&
         riscv_emit_jump(e, loop) && riscv_bind_label(e, done) &&
         rv_block_ret(e);
}

static int rv_keep_frame(const RvBlock *b) {
  return (6 * b->word + 15) & ~15;
}

static int rv_keep_moves(const RvBlock *b, int restore) {
  static const int regs[6] = {RISCV_RA, RISCV_A0, RISCV_A1,
                              RISCV_A2, RISCV_T1, RISCV_T2};
  int k;
  for (k = 0; k < 6; k++) {
    int ok = restore ? riscv_emit_load(b->e, b->load, regs[k], RISCV_SP,
                                       (int64_t)k * b->word)
                     : riscv_emit_store(b->e, b->store, regs[k], RISCV_SP,
                                        (int64_t)k * b->word);
    if (!ok) {
      return 0;
    }
  }
  return 1;
}

static int rv_emit_keep(RvProgram *p, RvRoutine *keep, RvRoutine *target) {
  RvBlock b = rv_block(p);
  int frame = rv_keep_frame(&b);
  int k;
  if (target->label < 0) {
    target->label = riscv_new_label(b.e);
  }
  target->used = 1;
  if (!riscv_bind_label(b.e, keep->label) ||
      !riscv_emit_add_imm(b.e, RISCV_SP, RISCV_SP, -frame) ||
      !rv_keep_moves(&b, 0)) {
    return 0;
  }
  for (k = 0; k < RV_KEEP_ARGS; k++) {
    if (!riscv_emit_load(b.e, b.load, RISCV_A0 + k, RISCV_SP,
                         (int64_t)frame + (int64_t)k * b.word)) {
      return 0;
    }
  }
  return riscv_emit_call(b.e, target->label) && rv_keep_moves(&b, 1) &&
         riscv_emit_add_imm(b.e, RISCV_SP, RISCV_SP, frame) &&
         riscv_emit_i(b.e, RISCV_OP_JALR, RISCV_ZERO, RISCV_T6, 0);
}

int rv_keep_area(int word) { return (RV_KEEP_ARGS * word + 15) & ~15; }

RvRoutine *rv_block_routine(RvProgram *p, const char *name) {
  if (strcmp(name, RV_COPY_NAME) == 0) {
    return &p->copy;
  }
  if (strcmp(name, RV_FILL_NAME) == 0) {
    return &p->fill;
  }
  if (strcmp(name, RV_MOVE_NAME) == 0) {
    return &p->move;
  }
  if (strcmp(name, RV_KEEP_FILL_NAME) == 0) {
    return &p->keep_fill;
  }
  if (strcmp(name, RV_KEEP_COPY_NAME) == 0) {
    return &p->keep_copy;
  }
  return NULL;
}

int rv_emit_block_routines(RvProgram *p) {
  return (!p->keep_fill.used || rv_emit_keep(p, &p->keep_fill, &p->fill)) &&
         (!p->keep_copy.used || rv_emit_keep(p, &p->keep_copy, &p->copy)) &&
         (!p->move.used || rv_emit_move(p)) &&
         (!p->copy.used || rv_emit_copy(p)) &&
         (!p->fill.used || rv_emit_fill(p));
}

static int rv_define_block(RvProgram *p, const RvRoutine *r, const char *name,
                           size_t text, size_t base) {
  return !r->used ||
         binary_emitter_define_symbol(p->emitter, name, BINARY_SYMBOL_LOCAL,
                                      text,
                                      base + riscv_label_offset(p->e, r->label),
                                      0);
}

int rv_define_block_routines(RvProgram *p, size_t text, size_t base) {
  return rv_define_block(p, &p->keep_fill, RV_KEEP_FILL_NAME, text, base) &&
         rv_define_block(p, &p->keep_copy, RV_KEEP_COPY_NAME, text, base) &&
         rv_define_block(p, &p->copy, RV_COPY_NAME, text, base) &&
         rv_define_block(p, &p->fill, RV_FILL_NAME, text, base) &&
         rv_define_block(p, &p->move, RV_MOVE_NAME, text, base);
}

int rv_block_routines_check(const RvProgram *p, char *error, size_t capacity) {
  static const char *const names[] = {RV_COPY_NAME, RV_FILL_NAME,
                                      RV_MOVE_NAME, RV_KEEP_FILL_NAME,
                                      RV_KEEP_COPY_NAME};
  size_t i;
  for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    if (ir_program_lookup_symbol(p->prog, names[i]) ||
        rv_find_fn(p, names[i])) {
      if (error && capacity) {
        snprintf(error, capacity,
                 "the program defines '%s', a name reserved for the RISC-V "
                 "block copy routines",
                 names[i]);
      }
      return 0;
    }
  }
  return 1;
}
