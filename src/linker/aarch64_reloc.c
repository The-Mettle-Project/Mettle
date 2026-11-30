#include "linker/aarch64_reloc.h"
#include "linker/linker_common.h"
#include "../common.h"

#include <stdlib.h>

enum {
  A64_ABS16 = 259,
  A64_PREL64 = 260,
  A64_PREL32 = 261,
  A64_PREL16 = 262,
  A64_MOVW_UABS_G0 = 263,
  A64_MOVW_UABS_G0_NC = 264,
  A64_MOVW_UABS_G1 = 265,
  A64_MOVW_UABS_G1_NC = 266,
  A64_MOVW_UABS_G2 = 267,
  A64_MOVW_UABS_G2_NC = 268,
  A64_MOVW_UABS_G3 = 269,
  A64_LD_PREL_LO19 = 273,
  A64_ADR_PREL_LO21 = 274,
  A64_ADR_PREL_PG_HI21 = 275,
  A64_ADR_PREL_PG_HI21_NC = 276,
  A64_ADD_ABS_LO12_NC = 277,
  A64_LDST8_ABS_LO12_NC = 278,
  A64_TSTBR14 = 279,
  A64_CONDBR19 = 280,
  A64_JUMP26 = 282,
  A64_CALL26 = 283,
  A64_LDST16_ABS_LO12_NC = 284,
  A64_LDST32_ABS_LO12_NC = 285,
  A64_LDST64_ABS_LO12_NC = 286,
  A64_LDST128_ABS_LO12_NC = 299,
  A64_ADR_GOT_PAGE = 311,
  A64_LD64_GOT_LO12_NC = 312,
  A64_TLSIE_ADR_GOTTPREL_PAGE21 = 541,
  A64_TLSIE_LD64_GOTTPREL_LO12_NC = 542,
  A64_TLSLE_MOVW_TPREL_G2 = 544,
  A64_TLSLE_MOVW_TPREL_G1 = 545,
  A64_TLSLE_MOVW_TPREL_G1_NC = 546,
  A64_TLSLE_MOVW_TPREL_G0 = 547,
  A64_TLSLE_MOVW_TPREL_G0_NC = 548,
  A64_TLSLE_ADD_TPREL_HI12 = 549,
  A64_TLSLE_ADD_TPREL_LO12 = 550,
  A64_TLSLE_ADD_TPREL_LO12_NC = 551,
  A64_TLSLE_LDST8_TPREL_LO12 = 552,
  A64_TLSLE_LDST8_TPREL_LO12_NC = 553,
  A64_TLSLE_LDST16_TPREL_LO12 = 554,
  A64_TLSLE_LDST16_TPREL_LO12_NC = 555,
  A64_TLSLE_LDST32_TPREL_LO12 = 556,
  A64_TLSLE_LDST32_TPREL_LO12_NC = 557,
  A64_TLSLE_LDST64_TPREL_LO12 = 558,
  A64_TLSLE_LDST64_TPREL_LO12_NC = 559
};

size_t link_aarch64_reloc_width(uint32_t type) {
  switch (type) {
  case R_AARCH64_ABS64:
  case A64_PREL64:
    return 8u;
  case A64_ABS16:
  case A64_PREL16:
    return 2u;
  case 258u:
  case A64_PREL32:
  case A64_MOVW_UABS_G0:
  case A64_MOVW_UABS_G0_NC:
  case A64_MOVW_UABS_G1:
  case A64_MOVW_UABS_G1_NC:
  case A64_MOVW_UABS_G2:
  case A64_MOVW_UABS_G2_NC:
  case A64_MOVW_UABS_G3:
  case A64_LD_PREL_LO19:
  case A64_ADR_PREL_LO21:
  case A64_ADR_PREL_PG_HI21:
  case A64_ADR_PREL_PG_HI21_NC:
  case A64_ADD_ABS_LO12_NC:
  case A64_LDST8_ABS_LO12_NC:
  case A64_TSTBR14:
  case A64_CONDBR19:
  case A64_JUMP26:
  case A64_CALL26:
  case A64_LDST16_ABS_LO12_NC:
  case A64_LDST32_ABS_LO12_NC:
  case A64_LDST64_ABS_LO12_NC:
  case A64_LDST128_ABS_LO12_NC:
  case A64_ADR_GOT_PAGE:
  case A64_LD64_GOT_LO12_NC:
    return 4u;
  default:
    return link_aarch64_reloc_is_tls(type) ? 4u : 0u;
  }
}

int link_aarch64_reloc_is_tls(uint32_t type) {
  return type == A64_TLSIE_ADR_GOTTPREL_PAGE21 ||
         type == A64_TLSIE_LD64_GOTTPREL_LO12_NC ||
         (type >= A64_TLSLE_MOVW_TPREL_G2 &&
          type <= A64_TLSLE_LDST64_TPREL_LO12_NC);
}

static int a64_signed_fits(int64_t value, unsigned bits) {
  int64_t limit = (int64_t)1 << (bits - 1u);
  return value >= -limit && value < limit;
}

static int a64_range_error(const char *what, const char *symbol_name,
                           int64_t value, char **error_message_out) {
  mettle_set_error(error_message_out,
                   "AArch64 %s relocation for symbol '%s' is out of range "
                   "(value 0x%llx)",
                   what, symbol_name ? symbol_name : "<unnamed>",
                   (unsigned long long)value);
  return 0;
}

static int a64_alignment_error(const char *what, const char *symbol_name,
                               int64_t value, unsigned bytes,
                               char **error_message_out) {
  mettle_set_error(error_message_out,
                   "AArch64 %s relocation for symbol '%s' needs an address "
                   "aligned to %u bytes (value 0x%llx)",
                   what, symbol_name ? symbol_name : "<unnamed>", bytes,
                   (unsigned long long)value);
  return 0;
}

static uint32_t a64_with_imm12(uint32_t insn, uint64_t imm12) {
  return (insn & ~(0xFFFu << 10)) | (uint32_t)((imm12 & 0xFFFu) << 10);
}

static uint32_t a64_with_imm16(uint32_t insn, uint64_t imm16) {
  return (insn & ~(0xFFFFu << 5)) | (uint32_t)((imm16 & 0xFFFFu) << 5);
}

static uint32_t a64_with_adr(uint32_t insn, int64_t imm21) {
  uint32_t lo = (uint32_t)imm21 & 3u;
  uint32_t hi = ((uint32_t)(imm21 >> 2)) & 0x7FFFFu;
  return (insn & 0x9F00001Fu) | (lo << 29) | (hi << 5);
}

static int a64_page_offset(const char *what, unsigned shift, int64_t value,
                           unsigned char *patch, const char *symbol_name,
                           char **error_message_out) {
  uint64_t low = (uint64_t)value & 0xFFFu;
  if (low & ((1u << shift) - 1u)) {
    return a64_alignment_error(what, symbol_name, value, 1u << shift,
                               error_message_out);
  }
  linker_write_u32(patch, a64_with_imm12(linker_read_u32(patch), low >> shift));
  return 1;
}

static int a64_page(int64_t value, uint64_t place, int checked,
                    unsigned char *patch, const char *symbol_name,
                    char **error_message_out) {
  int64_t pages = (int64_t)(((uint64_t)value & ~(uint64_t)0xFFFu) -
                            (place & ~(uint64_t)0xFFFu)) >>
                  12;
  if (checked && !a64_signed_fits(pages, 21u)) {
    return a64_range_error("ADRP", symbol_name, value, error_message_out);
  }
  linker_write_u32(patch, a64_with_adr(linker_read_u32(patch), pages));
  return 1;
}

static int a64_branch(const char *what, unsigned bits, unsigned lsb,
                      int64_t delta, unsigned char *patch,
                      const char *symbol_name, char **error_message_out) {
  uint32_t mask = ((1u << bits) - 1u) << lsb;
  if (delta & 3) {
    return a64_alignment_error(what, symbol_name, delta, 4u,
                               error_message_out);
  }
  if (!a64_signed_fits(delta >> 2, bits)) {
    return a64_range_error(what, symbol_name, delta, error_message_out);
  }
  linker_write_u32(patch, (linker_read_u32(patch) & ~mask) |
                              (((uint32_t)(delta >> 2) << lsb) & mask));
  return 1;
}

static int a64_movw(unsigned group, int64_t value, uint64_t limit,
                    unsigned char *patch, const char *symbol_name,
                    char **error_message_out) {
  if (limit && (uint64_t)value >= limit) {
    return a64_range_error("MOVW", symbol_name, value, error_message_out);
  }
  linker_write_u32(patch, a64_with_imm16(linker_read_u32(patch),
                                         (uint64_t)value >> (16u * group)));
  return 1;
}

static int a64_tls_offset(const char *what, unsigned shift, int checked,
                          int64_t value, unsigned char *patch,
                          const char *symbol_name, char **error_message_out) {
  if (checked && (uint64_t)value >= 0x1000u) {
    return a64_range_error(what, symbol_name, value, error_message_out);
  }
  return a64_page_offset(what, shift, value, patch, symbol_name,
                         error_message_out);
}

static int a64_got_load_to_add(unsigned char *patch, int64_t value,
                               const char *symbol_name,
                               char **error_message_out) {
  uint32_t insn = linker_read_u32(patch);
  if ((insn & 0xFFC00000u) != 0xF9400000u) {
    mettle_set_error(error_message_out,
                     "AArch64 GOT relocation for symbol '%s' is not on the "
                     "64-bit load this linker turns into an address add "
                     "(instruction 0x%08x)",
                     symbol_name ? symbol_name : "<unnamed>", (unsigned)insn);
    return 0;
  }
  linker_write_u32(patch, 0x91000000u | (insn & 0x3FFu) |
                              (uint32_t)(((uint64_t)value & 0xFFFu) << 10));
  return 1;
}

static int a64_gottprel_page_to_movz(unsigned char *patch, int64_t value,
                                     const char *symbol_name,
                                     char **error_message_out) {
  uint32_t insn = linker_read_u32(patch);
  if ((insn & 0x9F000000u) != 0x90000000u) {
    mettle_set_error(error_message_out,
                     "AArch64 initial-exec TLS relocation for symbol '%s' is "
                     "not on an ADRP (instruction 0x%08x)",
                     symbol_name ? symbol_name : "<unnamed>", (unsigned)insn);
    return 0;
  }
  if ((uint64_t)value >= ((uint64_t)1 << 32)) {
    return a64_range_error("TLS", symbol_name, value, error_message_out);
  }
  linker_write_u32(patch, 0xD2A00000u | (insn & 0x1Fu) |
                              (uint32_t)((((uint64_t)value >> 16) & 0xFFFFu)
                                         << 5));
  return 1;
}

static int a64_gottprel_load_to_movk(unsigned char *patch, int64_t value,
                                     const char *symbol_name,
                                     char **error_message_out) {
  uint32_t insn = linker_read_u32(patch);
  uint32_t rt = insn & 0x1Fu;
  uint32_t rn = (insn >> 5) & 0x1Fu;
  if ((insn & 0xFFC00000u) != 0xF9400000u || rt != rn) {
    mettle_set_error(error_message_out,
                     "AArch64 initial-exec TLS relocation for symbol '%s' is "
                     "not on a 64-bit load into its own base register "
                     "(instruction 0x%08x)",
                     symbol_name ? symbol_name : "<unnamed>", (unsigned)insn);
    return 0;
  }
  linker_write_u32(patch, 0xF2800000u | rt |
                              (uint32_t)(((uint64_t)value & 0xFFFFu) << 5));
  return 1;
}

static int a64_write_small(unsigned char *patch, unsigned bytes, int64_t field,
                           int64_t low, int64_t high, const char *what,
                           int64_t value, const char *symbol_name,
                           char **error_message_out) {
  if (field < low || field > high) {
    return a64_range_error(what, symbol_name, value, error_message_out);
  }
  if (bytes == 4) {
    linker_write_u32(patch, (uint32_t)field);
    return 1;
  }
  patch[0] = (unsigned char)((uint64_t)field & 0xFFu);
  patch[1] = (unsigned char)(((uint64_t)field >> 8) & 0xFFu);
  return 1;
}

static int a64_apply_data(unsigned char *patch, uint32_t type, int64_t value,
                          int64_t delta, const char *symbol_name,
                          char **error_message_out) {
  switch (type) {
  case R_AARCH64_ABS64:
    linker_write_u64(patch, (uint64_t)value);
    return 1;
  case 258u:
    return a64_write_small(patch, 4, value, INT32_MIN, (int64_t)UINT32_MAX, "ABS32",
                           value, symbol_name, error_message_out);
  case A64_ABS16:
    return a64_write_small(patch, 2, value, INT16_MIN, (int64_t)UINT16_MAX, "ABS16",
                           value, symbol_name, error_message_out);
  case A64_PREL64:
    linker_write_u64(patch, (uint64_t)delta);
    return 1;
  case A64_PREL32:
    return a64_write_small(patch, 4, delta, INT32_MIN, (int64_t)UINT32_MAX, "PREL32",
                           value, symbol_name, error_message_out);
  case A64_PREL16:
    return a64_write_small(patch, 2, delta, INT16_MIN, (int64_t)UINT16_MAX, "PREL16",
                           value, symbol_name, error_message_out);
  default:
    return -1;
  }
}

static int a64_apply_movw(unsigned char *patch, uint32_t type, int64_t value,
                          const char *symbol_name, char **error_message_out) {
  static const struct {
    uint32_t type;
    unsigned group;
    unsigned limit_bits;
  } movw[] = {{A64_MOVW_UABS_G0, 0u, 16u},        {A64_MOVW_UABS_G0_NC, 0u, 0u},
              {A64_MOVW_UABS_G1, 1u, 32u},        {A64_MOVW_UABS_G1_NC, 1u, 0u},
              {A64_MOVW_UABS_G2, 2u, 48u},        {A64_MOVW_UABS_G2_NC, 2u, 0u},
              {A64_MOVW_UABS_G3, 3u, 0u},         {A64_TLSLE_MOVW_TPREL_G2, 2u, 48u},
              {A64_TLSLE_MOVW_TPREL_G1, 1u, 32u}, {A64_TLSLE_MOVW_TPREL_G1_NC, 1u, 0u},
              {A64_TLSLE_MOVW_TPREL_G0, 0u, 16u}, {A64_TLSLE_MOVW_TPREL_G0_NC, 0u, 0u}};
  size_t i;
  for (i = 0; i < sizeof(movw) / sizeof(movw[0]); i++) {
    if (movw[i].type == type) {
      uint64_t limit = movw[i].limit_bits ? (uint64_t)1 << movw[i].limit_bits : 0u;
      return a64_movw(movw[i].group, value, limit, patch, symbol_name, error_message_out);
    }
  }
  return -1;
}

static int a64_apply_control(unsigned char *patch, uint32_t type, int64_t value,
                             int64_t delta, const char *symbol_name,
                             char **error_message_out) {
  switch (type) {
  case A64_LD_PREL_LO19:
  case A64_CONDBR19:
    return a64_branch(type == A64_CONDBR19 ? "CONDBR19" : "LD_PREL_LO19",
                      19u, 5u, delta, patch, symbol_name, error_message_out);
  case A64_TSTBR14:
    return a64_branch("TSTBR14", 14u, 5u, delta, patch, symbol_name,
                      error_message_out);
  case A64_JUMP26:
  case A64_CALL26:
    return a64_branch(type == A64_CALL26 ? "CALL26" : "JUMP26", 26u, 0u,
                      delta, patch, symbol_name, error_message_out);
  case A64_ADR_PREL_LO21:
    if (!a64_signed_fits(delta, 21u)) {
      return a64_range_error("ADR", symbol_name, value, error_message_out);
    }
    linker_write_u32(patch, a64_with_adr(linker_read_u32(patch), delta));
    return 1;
  default:
    return -1;
  }
}

static int a64_apply_page(unsigned char *patch, uint32_t type, int64_t value,
                          uint64_t place, const char *symbol_name,
                          char **error_message_out) {
  static const struct {
    uint32_t type;
    const char *what;
    unsigned shift;
  } offsets[] = {{A64_ADD_ABS_LO12_NC, "LO12", 0u},
                 {A64_LDST8_ABS_LO12_NC, "LO12", 0u},
                 {A64_LDST16_ABS_LO12_NC, "LDST16", 1u},
                 {A64_LDST32_ABS_LO12_NC, "LDST32", 2u},
                 {A64_LDST64_ABS_LO12_NC, "LDST64", 3u},
                 {A64_LDST128_ABS_LO12_NC, "LDST128", 4u}};
  size_t i;
  if (type == A64_ADR_PREL_PG_HI21 || type == A64_ADR_GOT_PAGE) {
    return a64_page(value, place, 1, patch, symbol_name, error_message_out);
  }
  if (type == A64_ADR_PREL_PG_HI21_NC) {
    return a64_page(value, place, 0, patch, symbol_name, error_message_out);
  }
  if (type == A64_LD64_GOT_LO12_NC) {
    return a64_got_load_to_add(patch, value, symbol_name, error_message_out);
  }
  for (i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
    if (offsets[i].type == type) {
      return a64_page_offset(offsets[i].what, offsets[i].shift, value, patch,
                             symbol_name, error_message_out);
    }
  }
  return -1;
}

static int a64_apply_tls(unsigned char *patch, uint32_t type, int64_t value,
                         const char *symbol_name, char **error_message_out) {
  static const struct {
    uint32_t type;
    const char *what;
    unsigned shift;
    int checked;
  } offsets[] = {{A64_TLSLE_ADD_TPREL_LO12, "TLS LO12", 0u, 1},
                 {A64_TLSLE_LDST8_TPREL_LO12, "TLS LO12", 0u, 1},
                 {A64_TLSLE_ADD_TPREL_LO12_NC, "TLS LO12", 0u, 0},
                 {A64_TLSLE_LDST8_TPREL_LO12_NC, "TLS LO12", 0u, 0},
                 {A64_TLSLE_LDST16_TPREL_LO12, "TLS LDST16", 1u, 1},
                 {A64_TLSLE_LDST16_TPREL_LO12_NC, "TLS LDST16", 1u, 0},
                 {A64_TLSLE_LDST32_TPREL_LO12, "TLS LDST32", 2u, 1},
                 {A64_TLSLE_LDST32_TPREL_LO12_NC, "TLS LDST32", 2u, 0},
                 {A64_TLSLE_LDST64_TPREL_LO12, "TLS LDST64", 3u, 1},
                 {A64_TLSLE_LDST64_TPREL_LO12_NC, "TLS LDST64", 3u, 0}};
  size_t i;
  if (type == A64_TLSIE_ADR_GOTTPREL_PAGE21) {
    return a64_gottprel_page_to_movz(patch, value, symbol_name, error_message_out);
  }
  if (type == A64_TLSIE_LD64_GOTTPREL_LO12_NC) {
    return a64_gottprel_load_to_movk(patch, value, symbol_name, error_message_out);
  }
  if (type == A64_TLSLE_ADD_TPREL_HI12) {
    if ((uint64_t)value >= ((uint64_t)1 << 24)) {
      return a64_range_error("TLS HI12", symbol_name, value, error_message_out);
    }
    linker_write_u32(patch, a64_with_imm12(linker_read_u32(patch), (uint64_t)value >> 12));
    return 1;
  }
  for (i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
    if (offsets[i].type == type) {
      return a64_tls_offset(offsets[i].what, offsets[i].shift, offsets[i].checked, value,
                            patch, symbol_name, error_message_out);
    }
  }
  return -1;
}

int link_aarch64_reloc_apply(unsigned char *patch, uint32_t type,
                             int64_t value, uint64_t place,
                             const char *symbol_name,
                             char **error_message_out) {
  int64_t delta = value - (int64_t)place;
  int applied = a64_apply_data(patch, type, value, delta, symbol_name, error_message_out);
  if (applied < 0) applied = a64_apply_movw(patch, type, value, symbol_name, error_message_out);
  if (applied < 0) {
    applied = a64_apply_control(patch, type, value, delta, symbol_name, error_message_out);
  }
  if (applied < 0) {
    applied = a64_apply_page(patch, type, value, place, symbol_name, error_message_out);
  }
  if (applied < 0) applied = a64_apply_tls(patch, type, value, symbol_name, error_message_out);
  if (applied >= 0) return applied;
  mettle_set_error(error_message_out,
                   "Unsupported AArch64 relocation type %u for symbol '%s'",
                   (unsigned)type, symbol_name ? symbol_name : "<unnamed>");
  return 0;
}

void link_aarch64_write_plt_entry(unsigned char *code, uint64_t entry_address,
                                  uint64_t slot_address) {
  int64_t pages = (int64_t)((slot_address & ~(uint64_t)0xFFFu) -
                            (entry_address & ~(uint64_t)0xFFFu)) >>
                  12;
  uint32_t lo12 = (uint32_t)(slot_address & 0xFFFu);
  linker_write_u32(code, a64_with_adr(0x90000010u, pages));
  linker_write_u32(code + 4, 0xF9400211u | ((lo12 >> 3) << 10));
  linker_write_u32(code + 8, 0xD61F0220u);
  linker_write_u32(code + 12, 0xD503201Fu);
}
