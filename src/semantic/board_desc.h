#ifndef BOARD_DESC_H
#define BOARD_DESC_H

#include "../parser/ast.h"

#include <stddef.h>
#include <stdint.h>

#define MTLC_BOARD_DESC_MAX_WIDTHS 2
#define MTLC_BOARD_DESC_MAX_HEADER_WORDS 16
#define MTLC_BOARD_DESC_NONE UINT64_MAX
#define MTLC_BOARD_DESC_ISA_TEXT 96

typedef struct {
  char name[32];
  int widths[MTLC_BOARD_DESC_MAX_WIDTHS];
  size_t width_count;
  uint64_t load_base;
  uint64_t ram_base;
  uint64_t ram_size;
  uint64_t stack_size;
  char container[16];
  uint32_t header[MTLC_BOARD_DESC_MAX_HEADER_WORDS];
  size_t header_count;
  uint64_t header_entry_word;
  uint64_t header_stack_word;
  uint64_t read_base;
  uint64_t uf2_family;
  char isa[MTLC_BOARD_DESC_MAX_WIDTHS][MTLC_BOARD_DESC_ISA_TEXT];
  size_t isa_count;
  char isa_max[MTLC_BOARD_DESC_MAX_WIDTHS][MTLC_BOARD_DESC_ISA_TEXT];
  size_t isa_max_count;
  char privilege[16];
  uint64_t rv32_base;
  char chip[32];
  char core[16];
  uint64_t harts;
  uint64_t flash_size;
  char crash_report[16];
  uint64_t trap_align;
} MtlcBoardDescription;

int board_desc_read(ASTNode *program, MtlcBoardDescription *out, char *error,
                    size_t error_size);

int board_desc_allows_width(const MtlcBoardDescription *board, int xlen);

int board_desc_is_uf2(const MtlcBoardDescription *board);

int board_desc_is_supervisor(const MtlcBoardDescription *board);

int board_desc_one_hart(const MtlcBoardDescription *board);

const char *board_desc_isa_for(const MtlcBoardDescription *board, int xlen);
const char *board_desc_isa_max_for(const MtlcBoardDescription *board,
                                   int xlen);

#endif
