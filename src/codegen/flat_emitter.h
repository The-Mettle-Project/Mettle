#ifndef MTLC_FLAT_EMITTER_H
#define MTLC_FLAT_EMITTER_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include "binary_emitter.h"

#define FLAT_LEGACY_HEAP_BYTES 262144u
#define FLAT_HEADER_MAX_WORDS 16
#define FLAT_UF2_BLOCK_BYTES 512u
#define FLAT_UF2_PAYLOAD_BYTES 256u
#define FLAT_UF2_MAGIC_START0 0x0A324655u
#define FLAT_UF2_MAGIC_START1 0x9E5D5157u
#define FLAT_UF2_MAGIC_END 0x0AB16F30u
#define FLAT_UF2_FLAG_FAMILY_ID_PRESENT 0x00002000u

typedef enum {
  FLAT_CONTAINER_RAW = 0,
  FLAT_CONTAINER_UF2,
  FLAT_CONTAINER_IHEX
} FlatContainer;

typedef enum {
  FLAT_SYMBOL_DATA_LOAD = 0,
  FLAT_SYMBOL_DATA_START,
  FLAT_SYMBOL_DATA_END,
  FLAT_SYMBOL_BSS_START,
  FLAT_SYMBOL_BSS_END,
  FLAT_SYMBOL_HEAP_START,
  FLAT_SYMBOL_HEAP_END,
  FLAT_SYMBOL_STACK_TOP,
  FLAT_SYMBOL_IMAGE_START,
  FLAT_SYMBOL_IMAGE_END,
  FLAT_SYMBOL_IMAGE_SIZE,
  FLAT_SYMBOL_ENTRY,
  FLAT_SYMBOL_COUNT
} FlatLayoutSymbol;

typedef struct {
  size_t section_index;
  uint64_t address;
  size_t file_offset;
  int stored;
} FlatPlacement;

typedef struct {
  const unsigned char *image;
  size_t size;
  uint64_t load_base;
  uint64_t entry;
  const FlatPlacement *places;
  size_t count;
  const uint64_t *symbols;
} FlatImage;

typedef int (*FlatImageSink)(void *context, const BinaryEmitter *emitter,
                             const FlatImage *image, char *error,
                             size_t error_size);

typedef struct {
  uint64_t load_base;
  int has_ram;
  uint64_t ram_base;
  uint64_t ram_size;
  uint64_t stack_size;
  uint32_t header[FLAT_HEADER_MAX_WORDS];
  size_t header_count;
  int has_entry_word;
  size_t entry_word;
  int has_stack_word;
  size_t stack_word;
  int has_read_base;
  uint64_t read_base;
  size_t pad_multiple;
  FlatContainer container;
  uint32_t uf2_family;
  int stack_check;
  const char *stack_map;
  FlatImageSink sink;
  void *sink_context;
} FlatLayout;

int binary_emitter_write_flat(BinaryEmitter *emitter, const char *path,
                              uint64_t image_base, const char *entry_symbol,
                              size_t pad_to, unsigned char pad_byte,
                              const unsigned char *trailer,
                              size_t trailer_size, char *error,
                              size_t error_size);

int binary_emitter_write_flat_layout(BinaryEmitter *emitter, const char *path,
                                     const FlatLayout *layout,
                                     const char *entry_symbol, char *error,
                                     size_t error_size);

uint64_t flat_layout_code_base(const FlatLayout *layout);

int binary_emitter_write_efi(BinaryEmitter *emitter, const char *path,
                             uint16_t machine, const char *entry_symbol,
                             char *error, size_t error_size);

int binary_emitter_write_elf_image(BinaryEmitter *emitter, const char *path,
                                   uint16_t machine, uint64_t base,
                                   const char *entry_symbol, char *error,
                                   size_t error_size);

const char *flat_layout_symbol_name(FlatLayoutSymbol symbol);
int flat_layout_symbol_known(const char *name);

#endif
