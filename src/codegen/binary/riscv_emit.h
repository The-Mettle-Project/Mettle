#ifndef CODEGEN_BINARY_RISCV_EMIT_H
#define CODEGEN_BINARY_RISCV_EMIT_H

#include "codegen/binary/riscv.h"
#include "codegen/binary_emitter.h"

#include <stddef.h>
#include <stdint.h>

typedef enum {
  RISCV_ITEM_INST = 0,
  RISCV_ITEM_LABEL,
  RISCV_ITEM_BRANCH,
  RISCV_ITEM_JUMP,
  RISCV_ITEM_CALL,
  RISCV_ITEM_LABEL_ADDRESS,
  RISCV_ITEM_SYMBOL_CALL,
  RISCV_ITEM_SYMBOL_PAIR,
  RISCV_ITEM_DATA,
  RISCV_ITEM_ALIGN,
  RISCV_ITEM_LABEL_DISTANCE
} RiscvItemKind;

typedef struct {
  RiscvItemKind kind;
  RiscvInst inst;
  int label;
  int base;
  char *symbol;
  int64_t addend;
  unsigned char *bytes;
  size_t byte_count;
  size_t alignment;
  size_t offset;
  size_t size;
  RiscvExtSet extensions;
  const char *compressed;
  int form;
  int pinned;
  int soft;
  int dbg;
  size_t pad;
  unsigned site;
} RiscvItem;

typedef enum {
  RISCV_RELOC_CALL = 0,
  RISCV_RELOC_PCREL_I,
  RISCV_RELOC_PCREL_S,
  RISCV_RELOC_ABS32,
  RISCV_RELOC_ABS64,
  RISCV_RELOC_JAL
} RiscvRelocKind;

typedef struct {
  size_t offset;
  RiscvRelocKind kind;
  const char *symbol;
  int64_t addend;
  int label;
} RiscvReloc;

typedef struct {
  size_t item;
  const char *file;
  size_t line;
  size_t column;
} RiscvLine;

typedef struct {
  int xlen;
  RiscvItem *items;
  size_t item_count;
  size_t item_cap;
  size_t *label_item;
  int label_count;
  int label_cap;
  unsigned char *code;
  size_t code_size;
  RiscvReloc *relocs;
  size_t reloc_count;
  int finalized;
  int error;
  char reason[512];
  RiscvExtSet extensions;
  uint64_t origin;
  int scratch_used;
  RiscvLine *lines;
  size_t line_count;
  size_t line_cap;
  int lines_on;
  int no_data;
  int no_bss;
  int *starts;
  size_t start_count;
  size_t start_cap;
  size_t *regions;
} RiscvEmit;

void riscv_emit_init(RiscvEmit *e, int xlen);
void riscv_emit_init_isa(RiscvEmit *e, const RiscvIsa *isa);
void riscv_emit_set_extensions(RiscvEmit *e, RiscvExtSet extensions);
RiscvExtSet riscv_emit_extensions(const RiscvEmit *e);
void riscv_emit_set_origin(RiscvEmit *e, uint64_t origin);
int riscv_emit_compressed(RiscvEmit *e, const char *name,
                          const RiscvInst *inst);
int riscv_emit_short_branch(RiscvEmit *e, RiscvOp op, int rs1, int label);
int riscv_emit_short_jump(RiscvEmit *e, int link, int label);
void riscv_emit_free(RiscvEmit *e);
int riscv_emit_note_line(RiscvEmit *e, const char *file, size_t line,
                         size_t column);
int riscv_emit_refresh(RiscvEmit *e, size_t from);

void riscv_fail(RiscvEmit *e, const char *fmt, ...);
int riscv_emit_failed(const RiscvEmit *e);
const char *riscv_error_reason(const RiscvEmit *e);

int riscv_emit(RiscvEmit *e, const RiscvInst *inst);
int riscv_emit_r(RiscvEmit *e, RiscvOp op, int rd, int rs1, int rs2);
int riscv_emit_i(RiscvEmit *e, RiscvOp op, int rd, int rs1, int64_t imm);
int riscv_emit_s(RiscvEmit *e, RiscvOp op, int rs2, int rs1, int64_t imm);
int riscv_emit_u(RiscvEmit *e, RiscvOp op, int rd, int64_t imm);
int riscv_emit_fixed(RiscvEmit *e, RiscvOp op);

int riscv_new_label(RiscvEmit *e);
int riscv_bind_label(RiscvEmit *e, int label);

int riscv_emit_branch(RiscvEmit *e, RiscvOp op, int rs1, int rs2, int label);
int riscv_emit_jump(RiscvEmit *e, int label);
int riscv_emit_call(RiscvEmit *e, int label);
int riscv_emit_link_call(RiscvEmit *e, int link, int label);
int riscv_emit_label_address(RiscvEmit *e, int rd, int label);

int riscv_emit_symbol_call(RiscvEmit *e, const char *symbol);
int riscv_emit_symbol_jump(RiscvEmit *e, int link, int via,
                           const char *symbol);
int riscv_emit_symbol_address(RiscvEmit *e, int rd, const char *symbol,
                              int64_t addend);
int riscv_emit_symbol_load(RiscvEmit *e, RiscvOp op, int rd,
                           const char *symbol, int64_t addend);
int riscv_emit_symbol_store(RiscvEmit *e, RiscvOp op, int rs2, int base,
                            const char *symbol, int64_t addend);

int riscv_emit_load_imm(RiscvEmit *e, int rd, int64_t value);
int riscv_emit_add_imm(RiscvEmit *e, int rd, int rs1, int64_t value);
int riscv_emit_load(RiscvEmit *e, RiscvOp op, int rd, int base,
                    int64_t offset);
int riscv_emit_store(RiscvEmit *e, RiscvOp op, int rs2, int base,
                     int64_t offset);

int riscv_emit_data(RiscvEmit *e, const void *bytes, size_t size);
int riscv_emit_symbol_word(RiscvEmit *e, const char *symbol, int64_t addend,
                           size_t size);
int riscv_emit_label_distance(RiscvEmit *e, int label, int base);
int riscv_emit_align(RiscvEmit *e, size_t alignment);
int riscv_emit_soft_align(RiscvEmit *e);

int riscv_emit_mark_start(RiscvEmit *e, int label);
int riscv_emit_finalize(RiscvEmit *e);
size_t riscv_label_offset(const RiscvEmit *e, int label);
int riscv_emit_to_section(RiscvEmit *e, BinaryEmitter *emitter,
                          size_t section_index, size_t *base_offset_out);

int riscv_patch_pcrel_pair(unsigned char *site, int64_t displacement,
                           int store_form);

#endif
