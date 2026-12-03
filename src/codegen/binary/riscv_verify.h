#ifndef CODEGEN_BINARY_RISCV_VERIFY_H
#define CODEGEN_BINARY_RISCV_VERIFY_H

#include "codegen/binary/riscv_mir.h"

enum {
  RM_V_DEFS = 1,
  RM_V_ISA = 2,
  RM_V_FLOATS = 4,
  RM_V_COLORS = 8,
  RM_V_PLACED = 16
};

int rm_verify_on(void);
void rm_verify_begin(const RvProgram *p);
void rm_verify_end(void);
void rm_verify_function(const char *name);
int rm_verify(RmFunc *m, const char *stage, unsigned what);
int rm_verify_frame(RmFunc *m, const RmFrame *fr);
int rm_verify_failed(void);
const char *rm_verify_reason(void);
int rm_verify_break(RmFunc *m, const char *mode);
int rm_verify_break_frame(RmFrame *fr);
int rm_verify_image(const RiscvEmit *e, RiscvExtSet extensions);

#endif
