#ifndef CODEGEN_BINARY_RISCV_IMAGE_H
#define CODEGEN_BINARY_RISCV_IMAGE_H

#include "codegen/binary/riscv_dwarf.h"
#include "codegen/binary/riscv_ir_internal.h"
#include "codegen/flat_emitter.h"

#include <stddef.h>
#include <stdint.h>

#define RV_IMAGE_SHT_ATTRIBUTES 0x70000003u
#define RV_IMAGE_PT_ATTRIBUTES 0x70000003u

typedef struct {
  RvProgram *p;
  size_t text;
  size_t base;
} RvImageContext;

typedef struct {
  const char *name;
  const char *link;
  uint64_t address;
  uint64_t size;
  size_t section;
  int function;
  int absolute;
} RvImageSymbol;

typedef struct {
  RvDwarfFunction *functions;
  size_t function_count;
  RvDwarfRow *rows;
  size_t row_count;
  char **files;
  size_t file_count;
  int owned;
  RvDwarfTypes types;
  const MtlcType **type_keys;
  char directory[4096];
} RvImageDebug;

unsigned rv_image_flags(const RvProgram *p);
int rv_image_attributes(const RvProgram *p, RiscvElfBuffer *out);
char *rv_image_display_name(const RvProgram *p, const char *link,
                            const char *const *all, size_t count);
int rv_image_symbols(const RvProgram *p, const BinaryEmitter *emitter,
                     const FlatImage *image, RvImageSymbol **out,
                     size_t *count);
void rv_image_symbols_free(RvImageSymbol *symbols, size_t count);
int rv_image_dwarf(const RvImageContext *c, const FlatImage *image,
                   const RvImageSymbol *symbols, size_t count,
                   RvDwarfOutput *out);

int rv_image_frame_steps(const RvImageContext *c, const RvFnInfo *info,
                         uint64_t code, RvDwarfFunction *f);
int rv_image_build(const RvImageDebug *d, int xlen, RvDwarfOutput *out);
void rv_image_debug_free(RvImageDebug *d);
int rv_image_keep(RvProgram *p, size_t text);
int rv_image_type(RvImageDebug *d, const MtlcType *type, int word);
int rv_image_variables(const RvProgram *p, const RvFnInfo *info,
                       RvImageDebug *d, RvDwarfFunction *f);
int rv_image_tracked(const RvProgram *p, const RvFnInfo *info,
                     const char *name, int param, const int *sizes, int size,
                     uint64_t bytes, RvDwarfVariable *v, int pair);
int rv_image_object(const RvProgram *p, const RvFnInfo *info,
                    const char *name, uint64_t bytes, RvDwarfVariable *v);
int rv_image_inlines(const RvProgram *p, const RvFnInfo *info, uint64_t code,
                     RvDwarfFunction *f);
void rv_image_inlines_free(RvDwarfFunction *f);
int rv_image_inline_variables(const RvProgram *p, const RvFnInfo *info,
                              RvImageDebug *d, RvDwarfFunction *f);
void rv_image_inlines_shift(RvDwarfFunction *f, uint64_t from, uint64_t to);
int rv_image_places(const RvProgram *p, const RvFnInfo *info, size_t k,
                    const int *sizes, uint64_t bytes, RvDwarfVariable *v);
int rv_image_globals(const RvProgram *p, const RvImageSymbol *symbols,
                     size_t count, RvImageDebug *d);
RvImageDebug *rv_image_gather(RvProgram *p, size_t text);
int rv_crash_table(RvProgram *p, size_t text, size_t base);
RvImageDebug *rv_image_take_pending(void);
int rv_image_rebase(RvImageDebug *d, const uint64_t *starts, const int *found);

int rv_image_sink(void *context, const BinaryEmitter *emitter,
                  const FlatImage *image, char *error, size_t error_size);

#endif
