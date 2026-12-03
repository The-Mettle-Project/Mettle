#include "codegen/binary/riscv_emit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UART_BASE 0x10000000LL
#define TEST_DEVICE 0x100000LL
#define TEST_PASS 0x5555LL
#define TEST_FAIL 0x3333LL
#define TRAP_STATUS 222LL
#define CSR_MSTATUS 0x300
#define CSR_MTVEC 0x305
#define CSR_MCAUSE 0x342

static void emit_csr(RiscvEmit *e, RiscvOp op, int rd, int rs1, int csr) {
  RiscvInst inst;
  memset(&inst, 0, sizeof(inst));
  inst.op = op;
  inst.rd = rd;
  inst.rs1 = rs1;
  inst.csr = csr;
  riscv_emit(e, &inst);
}

static void emit_putc(RiscvEmit *e, int ch) {
  riscv_emit_load_imm(e, RISCV_T1, UART_BASE);
  riscv_emit_load_imm(e, RISCV_T2, ch);
  riscv_emit_s(e, RISCV_OP_SB, RISCV_T2, RISCV_T1, 0);
}

static void emit_put_hex_byte(RiscvEmit *e) {
  int shift;
  for (shift = 4; shift >= 0; shift -= 4) {
    int letter = riscv_new_label(e);
    int emit = riscv_new_label(e);
    riscv_emit_i(e, RISCV_OP_SRLI, RISCV_T2, RISCV_A2, shift);
    riscv_emit_i(e, RISCV_OP_ANDI, RISCV_T2, RISCV_T2, 15);
    riscv_emit_load_imm(e, RISCV_T1, 10);
    riscv_emit_branch(e, RISCV_OP_BGE, RISCV_T2, RISCV_T1, letter);
    riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T2, RISCV_T2, '0');
    riscv_emit_jump(e, emit);
    riscv_bind_label(e, letter);
    riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T2, RISCV_T2, 'a' - 10);
    riscv_bind_label(e, emit);
    riscv_emit_load_imm(e, RISCV_T1, UART_BASE);
    riscv_emit_s(e, RISCV_OP_SB, RISCV_T2, RISCV_T1, 0);
  }
}

static void emit_exit(RiscvEmit *e, long long word, int spin) {
  riscv_emit_load_imm(e, RISCV_T0, TEST_DEVICE);
  riscv_emit_load_imm(e, RISCV_T1, word);
  riscv_emit_s(e, RISCV_OP_SW, RISCV_T1, RISCV_T0, 0);
  riscv_emit_jump(e, spin);
}

static int build(RiscvEmit *e, long long program_base, long long stack_top,
                 long long count) {
  int trap = riscv_new_label(e);
  int pass = riscv_new_label(e);
  int spin = riscv_new_label(e);
  int name = riscv_new_label(e);
  int vector = riscv_new_label(e);
  RiscvOp store_word = e->xlen == 64 ? RISCV_OP_SD : RISCV_OP_SW;
  const char *text = "trap ";
  const unsigned char name_bytes[8] = {'m', 'e', 't', 't', 'l', 'e', 0, 0};
  const unsigned char vector_bytes[16] = {0};
  size_t i;

  riscv_emit_u(e, RISCV_OP_LUI, RISCV_T0, 2);
  emit_csr(e, RISCV_OP_CSRRS, RISCV_ZERO, RISCV_T0, CSR_MSTATUS);
  riscv_emit_label_address(e, RISCV_T0, trap);
  emit_csr(e, RISCV_OP_CSRRW, RISCV_ZERO, RISCV_T0, CSR_MTVEC);
  riscv_emit_load_imm(e, RISCV_T1, stack_top);
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_SP, RISCV_T1, 0);
  riscv_emit_label_address(e, RISCV_A1, vector);
  riscv_emit_label_address(e, RISCV_T0, name);
  riscv_emit_s(e, store_word, RISCV_T0, RISCV_A1, 0);
  riscv_emit_load_imm(e, RISCV_A0, count);
  riscv_emit_load_imm(e, RISCV_T0, program_base);
  riscv_emit_i(e, RISCV_OP_JALR, RISCV_RA, RISCV_T0, 0);

  riscv_emit_i(e, RISCV_OP_ANDI, RISCV_T1, RISCV_A0, 255);
  riscv_emit_branch(e, RISCV_OP_BEQ, RISCV_T1, RISCV_ZERO, pass);
  riscv_emit_i(e, RISCV_OP_SLLI, RISCV_T1, RISCV_T1, 16);
  riscv_emit_load_imm(e, RISCV_T2, TEST_FAIL);
  riscv_emit_r(e, RISCV_OP_OR, RISCV_T1, RISCV_T1, RISCV_T2);
  riscv_emit_load_imm(e, RISCV_T0, TEST_DEVICE);
  riscv_emit_s(e, RISCV_OP_SW, RISCV_T1, RISCV_T0, 0);
  riscv_emit_jump(e, spin);

  riscv_bind_label(e, pass);
  emit_exit(e, TEST_PASS, spin);

  riscv_bind_label(e, spin);
  riscv_emit_jump(e, spin);

  riscv_emit_align(e, 4);
  riscv_bind_label(e, trap);
  for (i = 0; text[i]; i++) {
    emit_putc(e, text[i]);
  }
  emit_csr(e, RISCV_OP_CSRRS, RISCV_A2, RISCV_ZERO, CSR_MCAUSE);
  emit_put_hex_byte(e);
  emit_putc(e, '\n');
  emit_exit(e, (TRAP_STATUS << 16) | TEST_FAIL, spin);

  riscv_emit_align(e, 8);
  riscv_bind_label(e, name);
  riscv_emit_data(e, name_bytes, sizeof(name_bytes));
  riscv_bind_label(e, vector);
  riscv_emit_data(e, vector_bytes, sizeof(vector_bytes));

  return riscv_emit_finalize(e);
}

int main(int argc, char **argv) {
  RiscvEmit e;
  FILE *out;
  int xlen;
  long long program_base;
  long long stack_top;
  long long count = argc == 6 ? strtoll(argv[5], NULL, 0) : 1;
  int ok;

  if (argc != 5 && argc != 6) {
    fprintf(stderr,
            "usage: %s <32|64> <program-base> <stack-top> <out.bin> [argc]\n",
            argv[0]);
    return 2;
  }
  xlen = atoi(argv[1]);
  program_base = strtoll(argv[2], NULL, 0);
  stack_top = strtoll(argv[3], NULL, 0);
  if ((xlen != 32 && xlen != 64) || (stack_top & 15) != 0) {
    fprintf(stderr, "xlen must be 32 or 64 and the stack top 16-byte "
                    "aligned\n");
    return 2;
  }
  if (xlen == 32) {
    program_base = (long long)(int)(unsigned int)program_base;
    stack_top = (long long)(int)(unsigned int)stack_top;
  }

  riscv_emit_init(&e, xlen);
  ok = build(&e, program_base, stack_top, count);
  if (!ok) {
    fprintf(stderr, "shim: %s\n", riscv_error_reason(&e));
    riscv_emit_free(&e);
    return 1;
  }
  out = fopen(argv[4], "wb");
  if (!out || fwrite(e.code, 1, e.code_size, out) != e.code_size) {
    fprintf(stderr, "shim: cannot write %s\n", argv[4]);
    if (out) {
      fclose(out);
    }
    riscv_emit_free(&e);
    return 1;
  }
  fclose(out);
  riscv_emit_free(&e);
  return 0;
}
