#include "codegen/binary/riscv_ir_internal.h"

#include <stdio.h>
#include <string.h>

#define RV_MSTATUS 0x300
#define RV_MSTATUS_MIE 8
#define RV_AQRL 3
#define RV_RL 1

static const char *const rv_atomic_names[RV_ATOMIC_COUNT] = {
    "mettle_atomic_compare_exchange_i32", "mettle_atomic_exchange_i32",
    "mettle_atomic_inc_i32", "mettle_atomic_dec_i32"};

static const char *rv_callee_name(const RvProgram *p, const char *text) {
  const IRModuleSymbol *symbol;
  if (!text) {
    return NULL;
  }
  symbol = ir_program_lookup_symbol(p->prog, text);
  return symbol ? rv_link_name(symbol) : text;
}

static int rv_atomic_index(const char *name) {
  int k;
  for (k = 0; name && k < RV_ATOMIC_COUNT; k++) {
    if (strcmp(name, rv_atomic_names[k]) == 0) {
      return k;
    }
  }
  return -1;
}

static void rv_atomic_scan(RvProgram *p, const IRFunction *fn) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    int k;
    if (in->op != IR_OP_CALL) {
      continue;
    }
    k = rv_atomic_index(rv_callee_name(p, in->text));
    if (k >= 0 && !rv_find_fn(p, rv_atomic_names[k])) {
      p->atomic[k].used = 1;
    }
  }
}

static int rv_atomic_emit_inst(RiscvEmit *e, RiscvOp op, int rd, int rs1,
                               int rs2, int64_t imm) {
  RiscvInst inst;
  memset(&inst, 0, sizeof(inst));
  inst.op = op;
  inst.rd = rd;
  inst.rs1 = rs1;
  inst.rs2 = rs2;
  inst.imm = imm;
  return riscv_emit(e, &inst);
}

static int rv_atomic_csr(RiscvEmit *e, RiscvOp op, int rd, int source,
                         int64_t imm) {
  RiscvInst inst;
  memset(&inst, 0, sizeof(inst));
  inst.op = op;
  inst.rd = rd;
  inst.rs1 = source;
  inst.csr = RV_MSTATUS;
  inst.imm = imm;
  return riscv_emit(e, &inst);
}

static int rv_ret(RiscvEmit *e) {
  return riscv_emit_i(e, RISCV_OP_JALR, RISCV_ZERO, RISCV_RA, 0);
}

static RiscvOp rv_word_add(const RvProgram *p) {
  return p->xlen == 64 ? RISCV_OP_ADDIW : RISCV_OP_ADDI;
}

static int rv_amo_cas(RiscvEmit *e) {
  int again = riscv_new_label(e);
  int done = riscv_new_label(e);
  return riscv_bind_label(e, again) &&
         rv_atomic_emit_inst(e, RISCV_OP_LR_W, RISCV_T0, RISCV_A0, RISCV_ZERO,
                             RV_AQRL) &&
         riscv_emit_branch(e, RISCV_OP_BNE, RISCV_T0, RISCV_A2, done) &&
         rv_atomic_emit_inst(e, RISCV_OP_SC_W, RISCV_T1, RISCV_A0, RISCV_A1,
                             RV_RL) &&
         riscv_emit_branch(e, RISCV_OP_BNE, RISCV_T1, RISCV_ZERO, again) &&
         riscv_bind_label(e, done) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_T0, 0) && rv_ret(e);
}

static int rv_amo_add(const RvProgram *p, int delta) {
  RiscvEmit *e = p->e;
  return riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T0, RISCV_ZERO, delta) &&
         rv_atomic_emit_inst(e, RISCV_OP_AMOADD_W, RISCV_T1, RISCV_A0,
                             RISCV_T0, RV_AQRL) &&
         riscv_emit_i(e, rv_word_add(p), RISCV_A0, RISCV_T1, delta) &&
         rv_ret(e);
}

static int rv_amo_routine(const RvProgram *p, int k) {
  switch (k) {
  case 1:
    return rv_atomic_emit_inst(p->e, RISCV_OP_AMOSWAP_W, RISCV_A0, RISCV_A0,
                               RISCV_A1, RV_AQRL) &&
           rv_ret(p->e);
  case 2:
    return rv_amo_add(p, 1);
  default:
    return rv_amo_add(p, -1);
  }
}

static int rv_lrsc_body(const RvProgram *p, int k) {
  if (k == 1) {
    return riscv_emit_i(p->e, RISCV_OP_ADDI, RISCV_T2, RISCV_A1, 0);
  }
  return riscv_emit_i(p->e, rv_word_add(p), RISCV_T2, RISCV_T0,
                      k == 2 ? 1 : -1);
}

static int rv_lrsc_routine(const RvProgram *p, int k) {
  RiscvEmit *e = p->e;
  int again = riscv_new_label(e);
  return riscv_bind_label(e, again) &&
         rv_atomic_emit_inst(e, RISCV_OP_LR_W, RISCV_T0, RISCV_A0, RISCV_ZERO,
                             RV_AQRL) &&
         rv_lrsc_body(p, k) &&
         rv_atomic_emit_inst(e, RISCV_OP_SC_W, RISCV_T1, RISCV_A0, RISCV_T2,
                             RV_RL) &&
         riscv_emit_branch(e, RISCV_OP_BNE, RISCV_T1, RISCV_ZERO, again) &&
         (k == 1 ? riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_T0, 0)
                 : riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_T2, 0)) &&
         rv_ret(e);
}

static int rv_masked_body(const RvProgram *p, int k) {
  RiscvEmit *e = p->e;
  int skip;
  if (!riscv_emit_load(e, RISCV_OP_LW, RISCV_T0, RISCV_A0, 0)) {
    return 0;
  }
  switch (k) {
  case 0:
    skip = riscv_new_label(e);
    return riscv_emit_branch(e, RISCV_OP_BNE, RISCV_T0, RISCV_A2, skip) &&
           riscv_emit_store(e, RISCV_OP_SW, RISCV_A1, RISCV_A0, 0) &&
           riscv_bind_label(e, skip);
  case 1:
    return riscv_emit_store(e, RISCV_OP_SW, RISCV_A1, RISCV_A0, 0);
  default:
    return riscv_emit_i(e, rv_word_add(p), RISCV_T0, RISCV_T0,
                        k == 2 ? 1 : -1) &&
           riscv_emit_store(e, RISCV_OP_SW, RISCV_T0, RISCV_A0, 0);
  }
}

static int rv_masked_routine(const RvProgram *p, int k) {
  RiscvEmit *e = p->e;
  return rv_atomic_csr(e, RISCV_OP_CSRRCI, RISCV_T2, RISCV_ZERO,
                       RV_MSTATUS_MIE) &&
         rv_masked_body(p, k) &&
         riscv_emit_i(e, RISCV_OP_ANDI, RISCV_T2, RISCV_T2, RV_MSTATUS_MIE) &&
         rv_atomic_csr(e, RISCV_OP_CSRRS, RISCV_ZERO, RISCV_T2, 0) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_T0, 0) && rv_ret(e);
}

static int rv_atomic_has(const RvProgram *p, RiscvExtSet bit) {
  return (riscv_isa_implied(riscv_emit_extensions(p->e)) & bit) != 0;
}

static int rv_atomic_way(const RvProgram *p, int k) {
  if (k != 0 && rv_atomic_has(p, RISCV_EXT_ZAAMO)) {
    return 1;
  }
  if (rv_atomic_has(p, RISCV_EXT_ZALRSC)) {
    return 2;
  }
  return p->object ? -1 : 0;
}

static int rv_atomic_routine(const RvProgram *p, int k) {
  switch (rv_atomic_way(p, k)) {
  case 1:
    return rv_amo_routine(p, k);
  case 2:
    return k == 0 ? rv_amo_cas(p->e) : rv_lrsc_routine(p, k);
  case 0:
    return rv_masked_routine(p, k);
  default:
    riscv_fail(p->e,
               "%s needs %s on a Linux target, where interrupts cannot be "
               "masked to make it atomic; compile for an ISA with a (the "
               "riscv%d-linux default has it)",
               rv_atomic_names[k],
               k == 0 ? "the Zalrsc half of A (lr/sc)"
                      : "the Zaamo or the Zalrsc half of A",
               p->xlen);
    return 0;
  }
}

int rv_emit_atomics(RvProgram *p) {
  size_t i;
  int k;
  for (i = 0; i < p->fn_count; i++) {
    if (p->fns[i].reachable && p->fns[i].fn) {
      rv_atomic_scan(p, p->fns[i].fn);
    }
  }
  for (k = 0; k < RV_ATOMIC_COUNT; k++) {
    if (!p->atomic[k].used) {
      continue;
    }
    p->atomic[k].label = riscv_new_label(p->e);
    if (p->atomic[k].label < 0 ||
        !riscv_bind_label(p->e, p->atomic[k].label) ||
        !rv_atomic_routine(p, k)) {
      return 0;
    }
  }
  return 1;
}

int rv_define_atomics(RvProgram *p, size_t text, size_t base) {
  int k;
  for (k = 0; k < RV_ATOMIC_COUNT; k++) {
    if (p->atomic[k].used &&
        !binary_emitter_define_symbol(
            p->emitter, rv_atomic_names[k], BINARY_SYMBOL_GLOBAL, text,
            base + riscv_label_offset(p->e, p->atomic[k].label), 0)) {
      return 0;
    }
  }
  return 1;
}
