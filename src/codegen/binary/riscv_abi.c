#include "codegen/binary/riscv.h"

static const RiscvReg ARG_REGS[] = {RISCV_A0, RISCV_A1, RISCV_A2, RISCV_A3,
                                    RISCV_A4, RISCV_A5, RISCV_A6, RISCV_A7};

static const RiscvReg CALLEE_SAVED[] = {
    RISCV_S1, RISCV_S2, RISCV_S3, RISCV_S4,  RISCV_S5, RISCV_S6,
    RISCV_S7, RISCV_S8, RISCV_S9, RISCV_S10, RISCV_S11};

static const RiscvReg CALLER_SAVED[] = {
    RISCV_T0, RISCV_T1, RISCV_T2, RISCV_T3, RISCV_T4, RISCV_A0, RISCV_A1,
    RISCV_A2, RISCV_A3, RISCV_A4, RISCV_A5, RISCV_A6, RISCV_A7};

static const RiscvReg E_ARG_REGS[] = {RISCV_A0, RISCV_A1, RISCV_A2,
                                      RISCV_A3, RISCV_A4, RISCV_A5};

static const RiscvReg E_CALLEE_SAVED[] = {RISCV_S1};

static const RiscvReg E_CALLER_SAVED[] = {RISCV_T0, RISCV_T1, RISCV_T2,
                                          RISCV_A0, RISCV_A1, RISCV_A2,
                                          RISCV_A3, RISCV_A4, RISCV_A5};

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

#define RISCV_ABI(bits)                                                   \
  {                                                                       \
    bits, (bits) / 8, 16, ARG_REGS, COUNT(ARG_REGS), CALLEE_SAVED,        \
        COUNT(CALLEE_SAVED), CALLER_SAVED, COUNT(CALLER_SAVED), RISCV_A0, \
        RISCV_A1, RISCV_RA, RISCV_SP, RISCV_S0, RISCV_T6, RISCV_T5, 0     \
  }

static const RiscvAbi ILP32 = RISCV_ABI(32);
static const RiscvAbi LP64 = RISCV_ABI(64);
static const RiscvAbi ILP32E = {
    32,       4,        4,         E_ARG_REGS, COUNT(E_ARG_REGS),
    E_CALLEE_SAVED,     COUNT(E_CALLEE_SAVED), E_CALLER_SAVED,
    COUNT(E_CALLER_SAVED), RISCV_A0, RISCV_A1, RISCV_RA,
    RISCV_SP, RISCV_S0, RISCV_T2,  RISCV_T1,  1};

static const RiscvAbi LP64E = {
    64,       8,        8,         E_ARG_REGS, COUNT(E_ARG_REGS),
    E_CALLEE_SAVED,     COUNT(E_CALLEE_SAVED), E_CALLER_SAVED,
    COUNT(E_CALLER_SAVED), RISCV_A0, RISCV_A1, RISCV_RA,
    RISCV_SP, RISCV_S0, RISCV_T2,  RISCV_T1,  1};

const RiscvAbi *riscv_abi(int xlen) {
  if (xlen == 32) {
    return &ILP32;
  }
  return xlen == 64 ? &LP64 : NULL;
}

const RiscvAbi *riscv_abi_isa(int xlen, RiscvExtSet extensions) {
  if (extensions & RISCV_EXT_E) {
    return xlen == 32 ? &ILP32E : &LP64E;
  }
  return riscv_abi(xlen);
}

int riscv_reg_count(RiscvExtSet extensions) {
  return (extensions & RISCV_EXT_E) ? RISCV_E_REG_COUNT : RISCV_REG_COUNT;
}

int riscv_reg_is_callee_saved(int reg) {
  if (reg == RISCV_SP || reg == RISCV_S0 || reg == RISCV_S1) {
    return 1;
  }
  return reg >= RISCV_S2 && reg <= RISCV_S11;
}

int riscv_reg_is_allocatable(int reg) {
  if (reg < 0 || reg >= RISCV_REG_COUNT) {
    return 0;
  }
  if (reg <= RISCV_TP || reg == RISCV_S0) {
    return 0;
  }
  return reg != RISCV_T5 && reg != RISCV_T6;
}

int riscv_return_in_memory(const RiscvAbi *abi, int size) {
  return abi && size > 2 * abi->word_bytes;
}

static int round_up(int value, int alignment) {
  return (value + alignment - 1) / alignment * alignment;
}

static void clear_location(RiscvArgLocation *loc) {
  loc->kind = RISCV_ARG_ON_STACK;
  loc->by_reference = 0;
  loc->reg = -1;
  loc->reg_high = -1;
  loc->stack_offset = -1;
  loc->stack_size = 0;
  loc->float_bits = 0;
}

static void place_on_stack(RiscvArgState *st, RiscvArgLocation *loc, int size,
                           int alignment) {
  int w = st->abi->word_bytes;
  int align = alignment > w && !st->abi->e_base ? alignment : w;
  loc->stack_offset = round_up(st->stack_cursor, align);
  loc->stack_size = round_up(size, w);
  st->stack_cursor = loc->stack_offset + loc->stack_size;
}

static int take_reg(RiscvArgState *st) {
  return st->abi->arg_regs[st->next_reg++];
}

static void place_word(RiscvArgState *st, RiscvArgLocation *loc, int size,
                       int alignment) {
  if (st->next_reg < st->abi->arg_reg_count) {
    loc->kind = RISCV_ARG_IN_REGISTER;
    loc->reg = take_reg(st);
    return;
  }
  loc->kind = RISCV_ARG_ON_STACK;
  place_on_stack(st, loc, size, alignment);
}

static void place_pair(RiscvArgState *st, RiscvArgLocation *loc, int size,
                       int alignment) {
  int free_regs = st->abi->arg_reg_count - st->next_reg;
  if (free_regs >= 2) {
    loc->kind = RISCV_ARG_IN_REGISTER_PAIR;
    loc->reg = take_reg(st);
    loc->reg_high = take_reg(st);
    return;
  }
  if (free_regs == 1) {
    loc->kind = RISCV_ARG_SPLIT_REGISTER_STACK;
    loc->reg = take_reg(st);
    place_on_stack(st, loc, st->abi->word_bytes, alignment);
    return;
  }
  loc->kind = RISCV_ARG_ON_STACK;
  place_on_stack(st, loc, size, alignment);
}

static void place_aligned_pair(RiscvArgState *st, RiscvArgLocation *loc,
                               int size, int alignment) {
  if (st->next_reg % 2 != 0) {
    st->next_reg++;
  }
  if (st->next_reg + 2 > st->abi->arg_reg_count) {
    st->next_reg = st->abi->arg_reg_count;
  }
  place_pair(st, loc, size, alignment);
}

void riscv_arg_state_init(RiscvArgState *st, const RiscvAbi *abi) {
  st->abi = abi;
  st->next_reg = 0;
  st->stack_cursor = 0;
}

void riscv_arg_place(RiscvArgState *st, const RiscvArgSpec *arg,
                     RiscvArgLocation *loc) {
  int w = st->abi->word_bytes;
  int size = arg->size;
  int alignment = arg->alignment;
  clear_location(loc);
  if (size > 2 * w) {
    loc->by_reference = 1;
    size = w;
    alignment = w;
  }
  if (size <= w) {
    place_word(st, loc, size, alignment);
  } else if (arg->is_variadic && alignment == 2 * w && !st->abi->e_base) {
    place_aligned_pair(st, loc, size, alignment);
  } else {
    place_pair(st, loc, size, alignment);
  }
}

int riscv_compute_arg_layout(const RiscvAbi *abi, const RiscvArgSpec *args,
                             int count, RiscvArgLocation *out,
                             int *stack_bytes_out) {
  RiscvArgState st;
  int i;
  if (!abi || count < 0 || (count > 0 && (!args || !out))) {
    return 0;
  }
  for (i = 0; i < count; i++) {
    if (args[i].size <= 0 || args[i].alignment <= 0) {
      return 0;
    }
  }
  riscv_arg_state_init(&st, abi);
  for (i = 0; i < count; i++) {
    riscv_arg_place(&st, &args[i], &out[i]);
  }
  if (stack_bytes_out) {
    *stack_bytes_out = round_up(st.stack_cursor, abi->stack_alignment);
  }
  return 1;
}

int riscv_compute_float_layout(const RiscvAbi *abi, const RiscvArgSpec *args,
                               const unsigned char *floats, int count,
                               RiscvArgLocation *out, int *stack_bytes_out) {
  RiscvArgState st;
  int next_f = 0;
  int i;
  if (!abi || count < 0 || (count > 0 && (!args || !out || !floats))) {
    return 0;
  }
  for (i = 0; i < count; i++) {
    if (args[i].size <= 0 || args[i].alignment <= 0) {
      return 0;
    }
  }
  riscv_arg_state_init(&st, abi);
  for (i = 0; i < count; i++) {
    if (floats[i] && !args[i].is_variadic && next_f < 8) {
      clear_location(&out[i]);
      out[i].kind = RISCV_ARG_IN_FLOAT;
      out[i].reg = 10 + next_f++;
      out[i].float_bits = floats[i];
      continue;
    }
    riscv_arg_place(&st, &args[i], &out[i]);
  }
  if (stack_bytes_out) {
    *stack_bytes_out = round_up(st.stack_cursor, abi->stack_alignment);
  }
  return 1;
}
