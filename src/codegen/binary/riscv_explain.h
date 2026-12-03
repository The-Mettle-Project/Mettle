#ifndef CODEGEN_BINARY_RISCV_EXPLAIN_H
#define CODEGEN_BINARY_RISCV_EXPLAIN_H

#include "codegen/binary/riscv_ir_internal.h"

void riscv_explain_set_build(const char *board, int safe);
void riscv_explain_code(RvProgram *p);
int riscv_explain_op_cost(const RiscvInst *x, int xlen);
void riscv_explain_flush(void);
void riscv_explain_reasons(const char *fn, int winner);
void riscv_explain_reasons_json(const char *fn, int winner);
void riscv_explain_saves(const char *fn, int routine);
void riscv_explain_loops(const char *fn, const char *core);
void riscv_explain_loops_json(const char *fn, long long start);
void riscv_explain_program_notes(void);

#endif
