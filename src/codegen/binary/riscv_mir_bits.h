#ifndef CODEGEN_BINARY_RISCV_MIR_KB_H
#define CODEGEN_BINARY_RISCV_MIR_KB_H

#include <stdint.h>

typedef struct {
  uint64_t zero;
  uint64_t one;
} RmKb;

uint64_t rm_kb_mask(int width);
RmKb rm_kb_none(void);
RmKb rm_kb_const(int64_t value, int width);
RmKb rm_kb_fit(RmKb a, int width);
int rm_kb_known(RmKb a, int width);
int rm_kb_clash(RmKb a, RmKb b, int width);
RmKb rm_kb_meet(RmKb a, RmKb b);
RmKb rm_kb_join(RmKb a, RmKb b);
RmKb rm_kb_and(RmKb a, RmKb b);
RmKb rm_kb_or(RmKb a, RmKb b);
RmKb rm_kb_xor(RmKb a, RmKb b);
RmKb rm_kb_not(RmKb a, int width);
RmKb rm_kb_shl(RmKb a, int s, int width);
RmKb rm_kb_lshr(RmKb a, int s, int width);
RmKb rm_kb_ashr(RmKb a, int s, int width);
RmKb rm_kb_shift_by(RmKb a, RmKb amount, int kind, int width);
RmKb rm_kb_add(RmKb a, RmKb b, int width);
RmKb rm_kb_sub(RmKb a, RmKb b, int width);
RmKb rm_kb_mul(RmKb a, RmKb b, int width);
RmKb rm_kb_ext(RmKb a, int from, int sign, int width);
RmKb rm_kb_bool(int width);
RmKb rm_kb_equal(RmKb a, RmKb b, int width);
RmKb rm_kb_differ(RmKb a, RmKb b, int width);

#endif
