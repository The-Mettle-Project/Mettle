#include "flat_emitter.h"
#include "binary/riscv_emit.h"
#include "../linker/aarch64_reloc.h"

#include <stdarg.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  FlatPlacement *items;
  size_t count;
  size_t file_size;
  uint64_t symbols[FLAT_SYMBOL_COUNT];
  int has_symbols;
} FlatPlan;

static const char *const FLAT_SYMBOL_NAMES[FLAT_SYMBOL_COUNT] = {
    "__mettle_data_load", "__mettle_data_start", "__mettle_data_end",
    "__mettle_bss_start", "__mettle_bss_end",    "__mettle_heap_start",
    "__mettle_heap_end",  "__mettle_stack_top"};

const char *flat_layout_symbol_name(FlatLayoutSymbol symbol) {
  if ((int)symbol < 0 || symbol >= FLAT_SYMBOL_COUNT) {
    return NULL;
  }
  return FLAT_SYMBOL_NAMES[symbol];
}

static int flat_layout_symbol_index(const char *name) {
  int i;
  for (i = 0; name && i < FLAT_SYMBOL_COUNT; i++) {
    if (strcmp(name, FLAT_SYMBOL_NAMES[i]) == 0) {
      return i;
    }
  }
  return -1;
}

int flat_layout_symbol_known(const char *name) {
  return flat_layout_symbol_index(name) >= 0;
}

static uint64_t flat_align_up(uint64_t value, uint64_t alignment) {
  if (alignment > 1 && value % alignment) {
    value += alignment - value % alignment;
  }
  return value;
}

static void flat_fail(char *error, size_t error_size, const char *format, ...) {
  va_list arguments;
  if (!error || !error_size) {
    return;
  }
  va_start(arguments, format);
  vsnprintf(error, error_size, format, arguments);
  va_end(arguments);
}

static int flat_section_is_loadable(const BinarySection *section) {
  return section && section->kind != BINARY_SECTION_DEBUG && section->size > 0;
}

static int flat_section_rank(const BinarySection *section) {
  switch (section->kind) {
  case BINARY_SECTION_TEXT:
    return 0;
  case BINARY_SECTION_RDATA:
    return 1;
  case BINARY_SECTION_DATA:
    return 2;
  case BINARY_SECTION_INIT_ARRAY:
    return 3;
  case BINARY_SECTION_FINI_ARRAY:
    return 4;
  case BINARY_SECTION_BSS:
    return 6;
  default:
    return 5;
  }
}

static const BinarySymbol *flat_find_symbol(const BinaryEmitter *emitter,
                                            const char *name) {
  size_t i;
  for (i = 0; i < emitter->symbol_count; i++) {
    const BinarySymbol *symbol = &emitter->symbols[i];
    if (symbol->name && strcmp(symbol->name, name) == 0 &&
        symbol->binding != BINARY_SYMBOL_EXTERNAL) {
      return symbol;
    }
  }
  return NULL;
}

static int flat_entry_section(const BinaryEmitter *emitter,
                              const char *entry_symbol, size_t *entry_section,
                              char *error, size_t error_size) {
  const BinarySymbol *entry;
  *entry_section = (size_t)-1;
  if (!entry_symbol || !entry_symbol[0]) {
    return 1;
  }
  entry = flat_find_symbol(emitter, entry_symbol);
  if (!entry) {
    flat_fail(error, error_size,
              "flat image entry point '%s' is not defined in this program",
              entry_symbol);
    return 0;
  }
  if (entry->value != 0) {
    flat_fail(error, error_size,
              "flat image entry point '%s' is not the first byte of its "
              "section",
              entry_symbol);
    return 0;
  }
  *entry_section = entry->section_index;
  return 1;
}

static size_t flat_place_sections(const BinaryEmitter *emitter,
                                  size_t entry_section,
                                  FlatPlacement *placements,
                                  size_t *placement_count) {
  size_t cursor = 0;
  size_t i;
  int rank;

  *placement_count = 0;
  if (entry_section != (size_t)-1) {
    const BinarySection *section =
        binary_emitter_get_section_const(emitter, entry_section);
    if (flat_section_is_loadable(section)) {
      placements[*placement_count].section_index = entry_section;
      placements[*placement_count].file_offset = 0;
      (*placement_count)++;
      cursor = section->size;
    }
  }

  for (rank = 0; rank <= 6; rank++) {
    for (i = 0; i < emitter->section_count; i++) {
      const BinarySection *section =
          binary_emitter_get_section_const(emitter, i);
      size_t alignment;
      if (!flat_section_is_loadable(section) || i == entry_section ||
          flat_section_rank(section) != rank) {
        continue;
      }
      alignment = section->alignment ? section->alignment : 1;
      if (alignment > 1 && cursor % alignment) {
        cursor += alignment - (cursor % alignment);
      }
      placements[*placement_count].section_index = i;
      placements[*placement_count].file_offset = cursor;
      (*placement_count)++;
      cursor += section->size;
    }
  }
  return cursor;
}

static void flat_write_value(unsigned char *image, size_t site_offset,
                             uint64_t value, size_t bytes) {
  size_t i;
  for (i = 0; i < bytes; i++) {
    image[site_offset + i] = (unsigned char)((value >> (8 * i)) & 0xFFu);
  }
}

static int flat_apply_pcrel(unsigned char *image, size_t site_offset,
                            uint64_t site, uint64_t value,
                            const BinaryRelocation *relocation, char *error,
                            size_t error_size) {
  int64_t displacement = (int64_t)value - (int64_t)site;
  if (!riscv_patch_pcrel_pair(
          image + site_offset, displacement,
          relocation->kind == BINARY_RELOCATION_RISCV_PCREL_S)) {
    flat_fail(error, error_size,
              "flat image displacement to '%s' does not fit an auipc pair: "
              "the reference at 0x%llx is %lld bytes from 0x%llx, and an "
              "auipc pair reaches 2 GiB either way",
              relocation->symbol_name, (unsigned long long)site,
              (long long)displacement, (unsigned long long)value);
    return 0;
  }
  return 1;
}

static uint32_t flat_arm64_elf_type(BinaryRelocationKind kind) {
  switch (kind) {
  case BINARY_RELOCATION_ARM64_CALL26: return 283u;
  case BINARY_RELOCATION_ARM64_JUMP26: return 282u;
  case BINARY_RELOCATION_ARM64_ADR_PREL_PG_HI21: return 275u;
  case BINARY_RELOCATION_ARM64_ADD_ABS_LO12_NC: return 277u;
  case BINARY_RELOCATION_ARM64_LDST8_ABS_LO12_NC: return 278u;
  case BINARY_RELOCATION_ARM64_LDST16_ABS_LO12_NC: return 284u;
  case BINARY_RELOCATION_ARM64_LDST32_ABS_LO12_NC: return 285u;
  case BINARY_RELOCATION_ARM64_LDST64_ABS_LO12_NC: return 286u;
  case BINARY_RELOCATION_ARM64_LDST128_ABS_LO12_NC: return 299u;
  default: return 0u;
  }
}

static int flat_apply_arm64(unsigned char *image, size_t site_offset,
                            uint64_t site, uint64_t value, uint32_t type,
                            const BinaryRelocation *relocation, char *error,
                            size_t error_size) {
  char *message = NULL;
  if (link_aarch64_reloc_apply(image + site_offset, type, (int64_t)value,
                               site, relocation->symbol_name, &message)) {
    return 1;
  }
  flat_fail(error, error_size, "%s",
            message ? message
                    : "flat image cannot apply an AArch64 relocation");
  free(message);
  return 0;
}

static int flat_apply_relocation(unsigned char *image, size_t site_offset,
                                 uint64_t site, uint64_t target,
                                 const BinaryRelocation *relocation,
                                 char *error, size_t error_size) {
  uint64_t value = target + (uint64_t)(int64_t)relocation->addend;
  int64_t displacement;
  uint32_t arm64_type = flat_arm64_elf_type(relocation->kind);

  if (arm64_type) {
    return flat_apply_arm64(image, site_offset, site, value, arm64_type,
                            relocation, error, error_size);
  }
  switch (relocation->kind) {
  case BINARY_RELOCATION_REL32:
    displacement = (int64_t)target - (int64_t)(site + 4) + relocation->addend;
    if (displacement < -2147483648LL || displacement > 2147483647LL) {
      flat_fail(error, error_size,
                "flat image displacement to '%s' does not fit in 32 bits",
                relocation->symbol_name);
      return 0;
    }
    flat_write_value(image, site_offset, (uint64_t)displacement, 4);
    return 1;
  case BINARY_RELOCATION_ADDR64:
    flat_write_value(image, site_offset, value, 8);
    return 1;
  case BINARY_RELOCATION_REL16:
    displacement = (int64_t)target - (int64_t)(site + 2) + relocation->addend;
    if (displacement < -32768LL || displacement > 32767LL) {
      flat_fail(error, error_size,
                "flat image displacement to '%s' does not fit in 16 bits",
                relocation->symbol_name);
      return 0;
    }
    flat_write_value(image, site_offset, (uint64_t)displacement, 2);
    return 1;
  case BINARY_RELOCATION_ADDR16:
    if (value > 0xFFFFu) {
      flat_fail(error, error_size,
                "flat image address of '%s' does not fit in 16 bits",
                relocation->symbol_name);
      return 0;
    }
    flat_write_value(image, site_offset, value, 2);
    return 1;
  case BINARY_RELOCATION_ADDR32NB:
    flat_write_value(image, site_offset, value, 4);
    return 1;
  case BINARY_RELOCATION_RISCV_CALL:
  case BINARY_RELOCATION_RISCV_PCREL_I:
  case BINARY_RELOCATION_RISCV_PCREL_S:
    return flat_apply_pcrel(image, site_offset, site, value, relocation, error,
                            error_size);
  default:
    flat_fail(error, error_size,
              "flat image cannot apply relocation kind %d to '%s'",
              (int)relocation->kind, relocation->symbol_name);
    return 0;
  }
}

static const FlatPlacement *flat_placement_of(const FlatPlan *plan,
                                              size_t section_index) {
  size_t i;
  for (i = 0; i < plan->count; i++) {
    if (plan->items[i].section_index == section_index) {
      return &plan->items[i];
    }
  }
  return NULL;
}

static int flat_target_address(const BinaryEmitter *emitter,
                               const FlatPlan *plan,
                               const BinaryRelocation *relocation,
                               uint64_t *target, char *error,
                               size_t error_size) {
  const BinarySymbol *symbol =
      flat_find_symbol(emitter, relocation->symbol_name);
  const FlatPlacement *placed;
  int layout = flat_layout_symbol_index(relocation->symbol_name);
  if (!symbol && plan->has_symbols && layout >= 0) {
    *target = plan->symbols[layout];
    return 1;
  }
  if (!symbol) {
    const BinarySection *from =
        binary_emitter_get_section_const(emitter, relocation->section_index);
    flat_fail(error, error_size,
              "%s references '%s', which nothing in this program defines. A "
              "flat image links no library, so every name it uses has to be "
              "defined in it",
              from && from->name ? from->name : "the image",
              relocation->symbol_name ? relocation->symbol_name : "<null>");
    return 0;
  }
  placed = flat_placement_of(plan, symbol->section_index);
  if (!placed) {
    flat_fail(error, error_size,
              "flat image references '%s', which lives in a section the "
              "image does not load",
              relocation->symbol_name);
    return 0;
  }
  *target = placed->address + symbol->value;
  return 1;
}

static int flat_apply_relocations(const BinaryEmitter *emitter,
                                  unsigned char *image, const FlatPlan *plan,
                                  char *error, size_t error_size) {
  size_t i;
  for (i = 0; i < emitter->relocation_count; i++) {
    const BinaryRelocation *relocation = &emitter->relocations[i];
    const FlatPlacement *site =
        flat_placement_of(plan, relocation->section_index);
    uint64_t target = 0;
    if (!site || !site->stored) {
      continue;
    }
    if (!flat_target_address(emitter, plan, relocation, &target, error,
                             error_size) ||
        !flat_apply_relocation(image, site->file_offset + relocation->offset,
                               site->address + relocation->offset, target,
                               relocation, error, error_size)) {
      return 0;
    }
  }
  return 1;
}

static int flat_write_file(const char *path, const unsigned char *image,
                           size_t image_size, char *error, size_t error_size) {
  FILE *file = fopen(path, "wb");
  if (!file) {
    flat_fail(error, error_size, "could not open '%s' for writing", path);
    return 0;
  }
  if (image_size && fwrite(image, 1, image_size, file) != image_size) {
    flat_fail(error, error_size, "could not write '%s'", path);
    fclose(file);
    return 0;
  }
  fclose(file);
  return 1;
}

static int flat_image_size(const FlatPlan *plan, size_t pad_to,
                           size_t trailer_size, size_t *image_size,
                           char *error, size_t error_size) {
  size_t cursor = plan->file_size;
  *image_size = cursor;
  if (pad_to > *image_size) {
    *image_size = pad_to;
  }
  if (!trailer_size) {
    return 1;
  }
  if (!pad_to) {
    *image_size = cursor + trailer_size;
  } else if (pad_to < trailer_size || cursor > pad_to - trailer_size) {
    flat_fail(error, error_size,
              "flat image is %zu bytes, which leaves no room for its %zu "
              "byte trailer inside %zu bytes",
              cursor, trailer_size, pad_to);
    return 0;
  }
  return 1;
}

static void flat_copy_sections(const BinaryEmitter *emitter,
                               const FlatPlan *plan, unsigned char *image) {
  size_t i;
  for (i = 0; i < plan->count; i++) {
    const FlatPlacement *placed = &plan->items[i];
    const BinarySection *section =
        binary_emitter_get_section_const(emitter, placed->section_index);
    if (!placed->stored) {
      continue;
    }
    if (section->kind == BINARY_SECTION_BSS || !section->data) {
      memset(image + placed->file_offset, 0, section->size);
      continue;
    }
    memcpy(image + placed->file_offset, section->data, section->size);
  }
}

static int flat_sink(const BinaryEmitter *emitter, const FlatPlan *plan,
                     const FlatLayout *layout, uint64_t entry,
                     const unsigned char *image, size_t image_size,
                     char *error, size_t error_size) {
  FlatImage view;
  if (!layout || !layout->sink) {
    return 1;
  }
  view.image = image;
  view.size = image_size;
  view.load_base = layout->load_base;
  view.entry = entry;
  view.places = plan->items;
  view.count = plan->count;
  view.symbols = plan->symbols;
  return layout->sink(layout->sink_context, emitter, &view, error, error_size);
}

static int flat_write_plan(BinaryEmitter *emitter, const char *path,
                           const FlatPlan *plan, size_t pad_to,
                           unsigned char pad_byte,
                           const unsigned char *trailer, size_t trailer_size,
                           const FlatLayout *layout, uint64_t entry,
                           char *error, size_t error_size) {
  unsigned char *image;
  size_t image_size = 0;
  int result = 0;
  if (!trailer) {
    trailer_size = 0;
  }
  if (!flat_image_size(plan, pad_to, trailer_size, &image_size, error,
                       error_size)) {
    return 0;
  }
  image = (unsigned char *)malloc(image_size ? image_size : 1);
  if (!image) {
    flat_fail(error, error_size, "out of memory");
    return 0;
  }
  memset(image, pad_byte, image_size);
  flat_copy_sections(emitter, plan, image);
  if (flat_apply_relocations(emitter, image, plan, error, error_size)) {
    if (trailer_size) {
      memcpy(image + image_size - trailer_size, trailer, trailer_size);
    }
    result = flat_write_file(path, image, image_size, error, error_size) &&
             flat_sink(emitter, plan, layout, entry, image, image_size, error,
                       error_size);
  }
  free(image);
  return result;
}

static void flat_span(const BinaryEmitter *emitter, const FlatPlan *plan,
                      int lowest, int highest, uint64_t fallback,
                      uint64_t *start, uint64_t *end) {
  size_t i;
  int found = 0;
  *start = fallback;
  *end = fallback;
  for (i = 0; i < plan->count; i++) {
    const BinarySection *section =
        binary_emitter_get_section_const(emitter, plan->items[i].section_index);
    int rank = flat_section_rank(section);
    uint64_t from = plan->items[i].address;
    if (rank < lowest || rank > highest) {
      continue;
    }
    if (!found || from < *start) {
      *start = from;
    }
    if (!found || from + section->size > *end) {
      *end = from + section->size;
    }
    found = 1;
  }
}

static void flat_legacy_symbols(const BinaryEmitter *emitter, FlatPlan *plan,
                                uint64_t image_base) {
  uint64_t *s = plan->symbols;
  uint64_t image_end = image_base + plan->file_size;
  flat_span(emitter, plan, 6, 6, image_end, &s[FLAT_SYMBOL_BSS_START],
            &s[FLAT_SYMBOL_BSS_END]);
  flat_span(emitter, plan, 2, 5, s[FLAT_SYMBOL_BSS_START],
            &s[FLAT_SYMBOL_DATA_START], &s[FLAT_SYMBOL_DATA_END]);
  s[FLAT_SYMBOL_DATA_LOAD] = s[FLAT_SYMBOL_DATA_START];
  s[FLAT_SYMBOL_HEAP_START] = flat_align_up(image_end, 16);
  s[FLAT_SYMBOL_HEAP_END] = s[FLAT_SYMBOL_HEAP_START] + FLAT_LEGACY_HEAP_BYTES;
  s[FLAT_SYMBOL_STACK_TOP] = s[FLAT_SYMBOL_HEAP_END];
  plan->has_symbols = 1;
}

static int flat_plan_legacy(BinaryEmitter *emitter, uint64_t image_base,
                            const char *entry_symbol, FlatPlan *plan,
                            char *error, size_t error_size) {
  size_t entry_section = (size_t)-1;
  size_t i;
  if (!flat_entry_section(emitter, entry_symbol, &entry_section, error,
                          error_size)) {
    return 0;
  }
  plan->items = (FlatPlacement *)calloc(emitter->section_count + 1,
                                        sizeof(FlatPlacement));
  if (!plan->items) {
    flat_fail(error, error_size, "out of memory");
    return 0;
  }
  plan->file_size =
      flat_place_sections(emitter, entry_section, plan->items, &plan->count);
  for (i = 0; i < plan->count; i++) {
    plan->items[i].address = image_base + plan->items[i].file_offset;
    plan->items[i].stored = 1;
  }
  return 1;
}

int binary_emitter_write_flat(BinaryEmitter *emitter, const char *path,
                              uint64_t image_base, const char *entry_symbol,
                              size_t pad_to, unsigned char pad_byte,
                              const unsigned char *trailer,
                              size_t trailer_size, char *error,
                              size_t error_size) {
  FlatPlan plan;
  int result = 0;
  if (!emitter || !path) {
    flat_fail(error, error_size, "no emitter or output path");
    return 0;
  }
  memset(&plan, 0, sizeof(plan));
  if (flat_plan_legacy(emitter, image_base, entry_symbol, &plan, error,
                       error_size)) {
    result = flat_write_plan(emitter, path, &plan, pad_to, pad_byte, trailer,
                             trailer_size, NULL, 0, error, error_size);
  }
  free(plan.items);
  return result;
}

typedef struct {
  const BinaryEmitter *emitter;
  FlatPlan *plan;
  int lowest;
  int highest;
  uint64_t address;
  size_t file_offset;
  int stored;
  size_t skip;
} FlatRun;

static size_t flat_section_alignment(const BinarySection *section) {
  return section->alignment ? section->alignment : 1;
}

static void flat_place_one(FlatRun *run, size_t index) {
  const BinarySection *section =
      binary_emitter_get_section_const(run->emitter, index);
  size_t alignment = flat_section_alignment(section);
  uint64_t aligned = flat_align_up(run->address, alignment);
  FlatPlacement *placed = &run->plan->items[run->plan->count++];
  run->file_offset += (size_t)(aligned - run->address);
  placed->section_index = index;
  placed->address = aligned;
  placed->file_offset = run->file_offset;
  placed->stored = run->stored;
  run->address = aligned + section->size;
  run->file_offset += section->size;
}

static void flat_place_run(FlatRun *run) {
  int rank;
  size_t i;
  for (rank = run->lowest; rank <= run->highest; rank++) {
    for (i = 0; i < run->emitter->section_count; i++) {
      const BinarySection *section =
          binary_emitter_get_section_const(run->emitter, i);
      if (!flat_section_is_loadable(section) || i == run->skip ||
          flat_section_rank(section) != rank) {
        continue;
      }
      flat_place_one(run, i);
    }
  }
}

static int flat_board_is_one_region(const FlatLayout *layout) {
  return layout->load_base >= layout->ram_base &&
         layout->load_base - layout->ram_base < layout->ram_size;
}

static int flat_board_entry(const BinaryEmitter *emitter, size_t entry_section,
                            char *error, size_t error_size) {
  const BinarySection *section;
  if (entry_section == (size_t)-1) {
    return 1;
  }
  section = binary_emitter_get_section_const(emitter, entry_section);
  if (section && flat_section_rank(section) > 1) {
    flat_fail(error, error_size,
              "a board image starts with code, and its entry point is in "
              "writable data");
    return 0;
  }
  return 1;
}

static uint64_t flat_read_base(const FlatLayout *layout) {
  return layout->has_read_base ? layout->read_base : layout->load_base;
}

uint64_t flat_layout_code_base(const FlatLayout *layout) {
  return layout->load_base + 4u * (uint64_t)layout->header_count;
}

static void flat_board_place_code(FlatRun *run, size_t entry_section,
                                  const FlatLayout *layout) {
  const BinarySection *section =
      entry_section == (size_t)-1
          ? NULL
          : binary_emitter_get_section_const(run->emitter, entry_section);
  run->lowest = 0;
  run->highest = 0;
  run->stored = 1;
  run->skip = entry_section;
  if (section && flat_section_is_loadable(section)) {
    flat_place_one(run, entry_section);
  }
  flat_place_run(run);
  run->address = flat_read_base(layout) + run->file_offset;
  run->lowest = 1;
  run->highest = 1;
  flat_place_run(run);
}

static void flat_board_place_data(FlatRun *run, const FlatLayout *layout) {
  uint64_t *s = run->plan->symbols;
  size_t data_file = (size_t)flat_align_up(run->file_offset, 8);
  uint64_t in_ram = flat_board_is_one_region(layout)
                        ? layout->load_base + data_file
                        : layout->ram_base;
  s[FLAT_SYMBOL_DATA_LOAD] = flat_read_base(layout) + data_file;
  s[FLAT_SYMBOL_DATA_START] = in_ram;
  run->address = in_ram;
  run->file_offset = data_file;
  run->lowest = 2;
  run->highest = 5;
  flat_place_run(run);
  s[FLAT_SYMBOL_DATA_END] = flat_align_up(run->address, 8);
  run->plan->file_size =
      data_file + (size_t)(s[FLAT_SYMBOL_DATA_END] - in_ram);
}

static void flat_board_place_bss(FlatRun *run) {
  uint64_t *s = run->plan->symbols;
  size_t first = run->plan->count;
  run->address = s[FLAT_SYMBOL_DATA_END];
  run->stored = 0;
  run->lowest = 6;
  run->highest = 6;
  flat_place_run(run);
  s[FLAT_SYMBOL_BSS_START] = first < run->plan->count
                                 ? run->plan->items[first].address
                                 : s[FLAT_SYMBOL_DATA_END];
  s[FLAT_SYMBOL_BSS_END] = flat_align_up(run->address, 8);
}

static int flat_board_heap(FlatPlan *plan, const FlatLayout *layout,
                           char *error, size_t error_size) {
  uint64_t *s = plan->symbols;
  uint64_t ram_end = layout->ram_base + layout->ram_size;
  s[FLAT_SYMBOL_HEAP_START] = flat_align_up(s[FLAT_SYMBOL_BSS_END], 16);
  s[FLAT_SYMBOL_STACK_TOP] = ram_end;
  s[FLAT_SYMBOL_HEAP_END] = ram_end - layout->stack_size;
  if (layout->stack_size > layout->ram_size ||
      s[FLAT_SYMBOL_HEAP_START] < layout->ram_base ||
      s[FLAT_SYMBOL_HEAP_START] > s[FLAT_SYMBOL_HEAP_END]) {
    flat_fail(error, error_size,
              "the image's data reaches 0x%llx, past 0x%llx where the "
              "board's RAM (0x%llx, %llu bytes) keeps %llu bytes for the "
              "stack",
              (unsigned long long)s[FLAT_SYMBOL_HEAP_START],
              (unsigned long long)s[FLAT_SYMBOL_HEAP_END],
              (unsigned long long)layout->ram_base,
              (unsigned long long)layout->ram_size,
              (unsigned long long)layout->stack_size);
    return 0;
  }
  plan->has_symbols = 1;
  return 1;
}

static int flat_plan_board(BinaryEmitter *emitter, const FlatLayout *layout,
                           const char *entry_symbol, FlatPlan *plan,
                           char *error, size_t error_size) {
  size_t entry_section = (size_t)-1;
  FlatRun run;
  if (!flat_entry_section(emitter, entry_symbol, &entry_section, error,
                          error_size) ||
      !flat_board_entry(emitter, entry_section, error, error_size)) {
    return 0;
  }
  plan->items =
      (FlatPlacement *)calloc(emitter->section_count + 1, sizeof(FlatPlacement));
  if (!plan->items) {
    flat_fail(error, error_size, "out of memory");
    return 0;
  }
  memset(&run, 0, sizeof(run));
  run.emitter = emitter;
  run.plan = plan;
  run.file_offset = 4u * layout->header_count;
  run.address = flat_layout_code_base(layout);
  flat_board_place_code(&run, entry_section, layout);
  run.skip = entry_section;
  run.stored = 1;
  flat_board_place_data(&run, layout);
  flat_board_place_bss(&run);
  return flat_board_heap(plan, layout, error, error_size);
}

static int flat_header_value(const FlatPlan *plan, const FlatLayout *layout,
                             size_t word, uint32_t *value, char *error,
                             size_t error_size) {
  uint64_t wide = layout->header[word];
  if (layout->has_entry_word && word == layout->entry_word) {
    wide = flat_layout_code_base(layout);
  } else if (layout->has_stack_word && word == layout->stack_word) {
    wide = plan->symbols[FLAT_SYMBOL_STACK_TOP];
  }
  if (wide > 0xFFFFFFFFu) {
    flat_fail(error, error_size,
              "header word %zu would hold 0x%llx, which does not fit in 32 "
              "bits",
              word, (unsigned long long)wide);
    return 0;
  }
  *value = (uint32_t)wide;
  return 1;
}

static int flat_write_header(unsigned char *image, const FlatPlan *plan,
                             const FlatLayout *layout, char *error,
                             size_t error_size) {
  size_t i;
  for (i = 0; i < layout->header_count; i++) {
    uint32_t value = 0;
    if (!flat_header_value(plan, layout, i, &value, error, error_size)) {
      return 0;
    }
    flat_write_value(image, 4 * i, value, 4);
  }
  return 1;
}

static void flat_uf2_block(unsigned char *block, const unsigned char *payload,
                           uint32_t target, uint32_t number, uint32_t count,
                           uint32_t family) {
  memset(block, 0, FLAT_UF2_BLOCK_BYTES);
  flat_write_value(block, 0, FLAT_UF2_MAGIC_START0, 4);
  flat_write_value(block, 4, FLAT_UF2_MAGIC_START1, 4);
  flat_write_value(block, 8, FLAT_UF2_FLAG_FAMILY_ID_PRESENT, 4);
  flat_write_value(block, 12, target, 4);
  flat_write_value(block, 16, FLAT_UF2_PAYLOAD_BYTES, 4);
  flat_write_value(block, 20, number, 4);
  flat_write_value(block, 24, count, 4);
  flat_write_value(block, 28, family, 4);
  memcpy(block + 32, payload, FLAT_UF2_PAYLOAD_BYTES);
  flat_write_value(block, FLAT_UF2_BLOCK_BYTES - 4, FLAT_UF2_MAGIC_END, 4);
}

static int flat_write_uf2(const char *path, const unsigned char *image,
                          size_t image_size, const FlatLayout *layout,
                          char *error, size_t error_size) {
  size_t count = image_size / FLAT_UF2_PAYLOAD_BYTES;
  unsigned char *file;
  size_t i;
  int result;
  if (image_size % FLAT_UF2_PAYLOAD_BYTES ||
      layout->load_base + image_size > 0x100000000ull) {
    flat_fail(error, error_size,
              "a UF2 file carries whole 256-byte payloads at 32-bit "
              "addresses; this image is %zu bytes at 0x%llx",
              image_size, (unsigned long long)layout->load_base);
    return 0;
  }
  file = (unsigned char *)malloc(count ? count * FLAT_UF2_BLOCK_BYTES : 1);
  if (!file) {
    flat_fail(error, error_size, "out of memory");
    return 0;
  }
  for (i = 0; i < count; i++) {
    flat_uf2_block(file + i * FLAT_UF2_BLOCK_BYTES,
                   image + i * FLAT_UF2_PAYLOAD_BYTES,
                   (uint32_t)(layout->load_base + i * FLAT_UF2_PAYLOAD_BYTES),
                   (uint32_t)i, (uint32_t)count, layout->uf2_family);
  }
  result = flat_write_file(path, file, count * FLAT_UF2_BLOCK_BYTES, error,
                           error_size);
  free(file);
  return result;
}

static int flat_write_board(BinaryEmitter *emitter, const char *path,
                            const FlatPlan *plan, const FlatLayout *layout,
                            uint64_t entry, char *error, size_t error_size) {
  size_t image_size = plan->file_size;
  unsigned char *image;
  int result = 0;
  if (layout->pad_multiple > 1) {
    image_size = (size_t)flat_align_up(image_size, layout->pad_multiple);
  }
  image = (unsigned char *)calloc(image_size ? image_size : 1, 1);
  if (!image) {
    flat_fail(error, error_size, "out of memory");
    return 0;
  }
  flat_copy_sections(emitter, plan, image);
  if (flat_apply_relocations(emitter, image, plan, error, error_size) &&
      flat_write_header(image, plan, layout, error, error_size)) {
    result = layout->container == FLAT_CONTAINER_UF2
                 ? flat_write_uf2(path, image, image_size, layout, error,
                                  error_size)
                 : flat_write_file(path, image, image_size, error,
                                   error_size);
    result = result && flat_sink(emitter, plan, layout, entry, image,
                                 image_size, error, error_size);
  }
  free(image);
  return result;
}

static int flat_read_file(const char *path, unsigned char **data,
                          size_t *size) {
  FILE *file = fopen(path, "rb");
  long length;
  *data = NULL;
  if (!file || fseek(file, 0, SEEK_END) != 0 || (length = ftell(file)) < 0 ||
      fseek(file, 0, SEEK_SET) != 0) {
    if (file) {
      fclose(file);
    }
    return 0;
  }
  *size = (size_t)length;
  *data = (unsigned char *)malloc(*size ? *size : 1);
  if (!*data || (*size && fread(*data, 1, *size, file) != *size)) {
    free(*data);
    *data = NULL;
    fclose(file);
    return 0;
  }
  fclose(file);
  return 1;
}

static void flat_ihex_record(FILE *out, unsigned type, unsigned address,
                             const unsigned char *bytes, size_t count) {
  unsigned sum = (unsigned)count + (address >> 8) + (address & 0xFFu) + type;
  size_t i;
  fprintf(out, ":%02X%04X%02X", (unsigned)count, address & 0xFFFFu, type);
  for (i = 0; i < count; i++) {
    fprintf(out, "%02X", bytes[i]);
    sum += bytes[i];
  }
  fprintf(out, "%02X\n", (0x100u - (sum & 0xFFu)) & 0xFFu);
}

static void flat_ihex_word(unsigned char *bytes, uint32_t value, int count) {
  int i;
  for (i = 0; i < count; i++) {
    bytes[i] = (unsigned char)(value >> (8 * (count - 1 - i)));
  }
}

static void flat_ihex_body(FILE *out, const unsigned char *image, size_t size,
                           uint64_t base, uint64_t entry) {
  uint32_t upper = 0xFFFFFFFFu;
  unsigned char word[4];
  size_t at = 0;
  while (at < size) {
    uint64_t address = base + at;
    size_t room = 0x10000u - (size_t)(address & 0xFFFFu);
    size_t count = size - at < 16 ? size - at : 16;
    if (count > room) {
      count = room;
    }
    if ((uint32_t)(address >> 16) != upper) {
      upper = (uint32_t)(address >> 16);
      flat_ihex_word(word, upper, 2);
      flat_ihex_record(out, 4, 0, word, 2);
    }
    flat_ihex_record(out, 0, (unsigned)(address & 0xFFFFu), image + at, count);
    at += count;
  }
  flat_ihex_word(word, (uint32_t)entry, 4);
  flat_ihex_record(out, 5, 0, word, 4);
  flat_ihex_record(out, 1, 0, NULL, 0);
}

static int flat_rewrite_ihex(const char *path, const FlatLayout *layout,
                             char *error, size_t error_size) {
  unsigned char *image;
  size_t size = 0;
  FILE *out;
  int ok;
  if (!flat_read_file(path, &image, &size)) {
    flat_fail(error, error_size, "could not read back '%s'", path);
    return 0;
  }
  if (layout->load_base + size > 0x100000000ull) {
    free(image);
    flat_fail(error, error_size,
              "an Intel HEX file addresses 32 bits; this image is %zu bytes "
              "at 0x%llx",
              size, (unsigned long long)layout->load_base);
    return 0;
  }
  out = fopen(path, "w");
  if (!out) {
    free(image);
    flat_fail(error, error_size, "could not open '%s' for writing", path);
    return 0;
  }
  flat_ihex_body(out, image, size, layout->load_base,
                 flat_layout_code_base(layout));
  ok = fflush(out) == 0 && !ferror(out);
  ok = fclose(out) == 0 && ok;
  free(image);
  if (!ok) {
    flat_fail(error, error_size, "could not write '%s'", path);
  }
  return ok;
}

static uint64_t flat_entry_address(const BinaryEmitter *emitter,
                                   const FlatPlan *plan,
                                   const char *entry_symbol) {
  const BinarySymbol *entry =
      entry_symbol ? flat_find_symbol(emitter, entry_symbol) : NULL;
  const FlatPlacement *placed =
      entry ? flat_placement_of(plan, entry->section_index) : NULL;
  return placed ? placed->address + entry->value
                : plan->count ? plan->items[0].address : 0;
}

int binary_emitter_write_flat_layout(BinaryEmitter *emitter, const char *path,
                                     const FlatLayout *layout,
                                     const char *entry_symbol, char *error,
                                     size_t error_size) {
  FlatPlan plan;
  int planned;
  int result = 0;
  if (!emitter || !path || !layout) {
    flat_fail(error, error_size, "no emitter, output path or layout");
    return 0;
  }
  memset(&plan, 0, sizeof(plan));
  if (layout->has_ram) {
    planned = flat_plan_board(emitter, layout, entry_symbol, &plan, error,
                              error_size);
  } else {
    planned = flat_plan_legacy(emitter, layout->load_base, entry_symbol, &plan,
                               error, error_size);
    if (planned) {
      flat_legacy_symbols(emitter, &plan, layout->load_base);
    }
  }
  if (planned && layout->has_ram) {
    result = flat_write_board(emitter, path, &plan, layout,
                              flat_entry_address(emitter, &plan, entry_symbol),
                              error, error_size);
  } else if (planned) {
    result = flat_write_plan(emitter, path, &plan, 0, 0, NULL, 0, layout,
                             flat_entry_address(emitter, &plan, entry_symbol),
                             error, error_size);
  }
  free(plan.items);
  if (result && layout->container == FLAT_CONTAINER_IHEX) {
    result = flat_rewrite_ihex(path, layout, error, error_size);
  }
  return result;
}
