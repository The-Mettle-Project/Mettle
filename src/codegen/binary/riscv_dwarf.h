#ifndef CODEGEN_BINARY_RISCV_DWARF_H
#define CODEGEN_BINARY_RISCV_DWARF_H

#include "codegen/binary/riscv_elf.h"

#include <stddef.h>
#include <stdint.h>

#define RV_DWARF_MAX_SAVES 32

typedef struct {
  uint64_t at;
  int64_t cfa;
  int count;
  int reg[RV_DWARF_MAX_SAVES];
  int64_t slot[RV_DWARF_MAX_SAVES];
} RvDwarfStep;

typedef enum {
  RV_DWARF_BASE = 0,
  RV_DWARF_POINTER,
  RV_DWARF_STRUCT,
  RV_DWARF_ARRAY,
  RV_DWARF_ENUM,
  RV_DWARF_OPAQUE
} RvDwarfTypeKind;

typedef struct {
  char *name;
  int type;
  int64_t value;
} RvDwarfMember;

typedef struct {
  RvDwarfTypeKind kind;
  char *name;
  unsigned encoding;
  uint64_t size;
  int base;
  uint64_t count;
  size_t first;
  size_t members;
} RvDwarfType;

typedef struct {
  uint64_t from;
  uint64_t to;
  unsigned char expr[28];
  int size;
} RvDwarfRange;

typedef struct {
  char *name;
  int type;
  int parameter;
  int constant;
  int64_t value;
  int located;
  int64_t slot;
  uint64_t from;
  uint64_t to;
  RvDwarfRange *ranges;
  size_t range_count;
} RvDwarfVariable;

typedef struct {
  char *name;
  char *linkage;
  int type;
  uint64_t address;
} RvDwarfGlobal;

typedef struct {
  RvDwarfType *types;
  size_t type_count;
  RvDwarfMember *members;
  size_t member_count;
  RvDwarfVariable *variables;
  size_t variable_count;
  RvDwarfGlobal *globals;
  size_t global_count;
} RvDwarfTypes;

typedef struct {
  unsigned site;
  char *callee;
  char *call_file;
  size_t call_line;
  size_t parent;
  uint64_t *ranges;
  size_t range_count;
  size_t first_variable;
  size_t variables;
} RvDwarfInline;

typedef struct {
  const char *name;
  const char *linkage;
  const char *file;
  size_t line;
  uint64_t start;
  uint64_t end;
  const RvDwarfStep *steps;
  size_t step_count;
  int interrupt;
  int result;
  size_t first_variable;
  size_t variables;
  RvDwarfInline *inlines;
  size_t inline_count;
} RvDwarfFunction;

typedef struct {
  uint64_t address;
  const char *file;
  size_t line;
  size_t column;
} RvDwarfRow;

typedef struct {
  int xlen;
  const char *directory;
  const char *producer;
  const RvDwarfFunction *functions;
  size_t function_count;
  const RvDwarfRow *rows;
  size_t row_count;
  const RvDwarfTypes *types;
} RvDwarfInput;

typedef struct {
  RiscvElfBuffer abbrev;
  RiscvElfBuffer info;
  RiscvElfBuffer line;
  RiscvElfBuffer aranges;
  RiscvElfBuffer ranges;
  RiscvElfBuffer str;
  RiscvElfBuffer frame;
  RiscvElfBuffer loc;
} RvDwarfOutput;

int rv_dwarf_frames(const RvDwarfInput *in, RiscvElfBuffer *frame);
int rv_dwarf_build(const RvDwarfInput *in, RvDwarfOutput *out);
void rv_dwarf_free(RvDwarfOutput *out);

int rv_dwarf_uleb(RiscvElfBuffer *b, uint64_t value);
int rv_dwarf_sleb(RiscvElfBuffer *b, int64_t value);
int rv_dwarf_word(RiscvElfBuffer *b, uint64_t value, size_t size);

#endif
