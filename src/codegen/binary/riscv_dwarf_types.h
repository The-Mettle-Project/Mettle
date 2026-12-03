#ifndef CODEGEN_BINARY_RISCV_DWARF_TYPES_H
#define CODEGEN_BINARY_RISCV_DWARF_TYPES_H

#include "codegen/binary/riscv_dwarf.h"

enum {
  RV_DWARF_ABBREV_UNIT = 1,
  RV_DWARF_ABBREV_LEAF,
  RV_DWARF_ABBREV_SCOPE,
  RV_DWARF_ABBREV_SCOPE_TYPED,
  RV_DWARF_ABBREV_LEAF_TYPED,
  RV_DWARF_ABBREV_PARAMETER,
  RV_DWARF_ABBREV_VARIABLE,
  RV_DWARF_ABBREV_GLOBAL,
  RV_DWARF_ABBREV_BASE,
  RV_DWARF_ABBREV_POINTER,
  RV_DWARF_ABBREV_VOID_POINTER,
  RV_DWARF_ABBREV_STRUCT,
  RV_DWARF_ABBREV_MEMBER,
  RV_DWARF_ABBREV_ARRAY,
  RV_DWARF_ABBREV_SUBRANGE,
  RV_DWARF_ABBREV_ENUM,
  RV_DWARF_ABBREV_ENUMERATOR,
  RV_DWARF_ABBREV_OPAQUE,
  RV_DWARF_ABBREV_EMPTY_ENUM,
  RV_DWARF_ABBREV_PARAMETER_CONSTANT,
  RV_DWARF_ABBREV_PARAMETER_LOCATED,
  RV_DWARF_ABBREV_VARIABLE_LOCATED,
  RV_DWARF_ABBREV_ABSTRACT,
  RV_DWARF_ABBREV_INLINED
};

typedef struct {
  RiscvElfBuffer *loc;
  uint64_t start;
  size_t address_size;
} RvDwarfPlace;

int rv_dwarf_types_strp(RiscvElfBuffer *info, RiscvElfBuffer *str,
                        const char *text);
int rv_dwarf_types_emit(RiscvElfBuffer *info, RiscvElfBuffer *str,
                        const RvDwarfTypes *t, uint64_t unit, uint64_t *at);
int rv_dwarf_types_ref(RiscvElfBuffer *info, const RvDwarfTypes *t,
                       const uint64_t *at, int type);
int rv_dwarf_types_globals(RiscvElfBuffer *info, RiscvElfBuffer *str,
                           const RvDwarfTypes *t, const uint64_t *at,
                           size_t address_size);
int rv_dwarf_types_locals(RiscvElfBuffer *info, RiscvElfBuffer *str,
                          const RvDwarfTypes *t, const uint64_t *at,
                          size_t first, size_t count,
                          const RvDwarfPlace *place);
void rv_dwarf_types_free(RvDwarfTypes *t);

#endif
