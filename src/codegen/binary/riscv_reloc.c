#include "codegen/binary/riscv_emit.h"

#define RISCV_OPCODE_MASK 0x7Fu
#define RISCV_OPCODE_AUIPC 0x17u

static uint32_t riscv_read_word(const unsigned char *bytes) {
  return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
         ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static void riscv_write_word(unsigned char *bytes, uint32_t word) {
  bytes[0] = (unsigned char)(word & 0xFFu);
  bytes[1] = (unsigned char)((word >> 8) & 0xFFu);
  bytes[2] = (unsigned char)((word >> 16) & 0xFFu);
  bytes[3] = (unsigned char)((word >> 24) & 0xFFu);
}

int riscv_patch_pcrel_pair(unsigned char *site, int64_t displacement,
                           int store_form) {
  const int64_t lowest = -2147483648LL - 0x800LL;
  const int64_t highest = 2147483647LL - 0x800LL;
  uint32_t upper_word;
  uint32_t lower_word;
  int64_t upper;
  uint32_t lower;

  if (!site || displacement < lowest || displacement > highest) {
    return 0;
  }
  upper_word = riscv_read_word(site);
  lower_word = riscv_read_word(site + 4);
  if ((upper_word & RISCV_OPCODE_MASK) != RISCV_OPCODE_AUIPC) {
    return 0;
  }
  upper = (displacement + 0x800LL) >> 12;
  lower = (uint32_t)(displacement - upper * 4096LL) & 0xFFFu;
  upper_word = (upper_word & 0xFFFu) | (((uint32_t)upper & 0xFFFFFu) << 12);
  if (store_form) {
    lower_word = (lower_word & 0x01FFF07Fu) | ((lower >> 5) << 25) |
                 ((lower & 0x1Fu) << 7);
  } else {
    lower_word = (lower_word & 0x000FFFFFu) | (lower << 20);
  }
  riscv_write_word(site, upper_word);
  riscv_write_word(site + 4, lower_word);
  return 1;
}
