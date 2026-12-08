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

static void flat_image_symbols(const BinaryEmitter *emitter, FlatPlan *plan,
                               uint64_t base, const char *entry_symbol);
static void flat_legacy_symbols(const BinaryEmitter *emitter, FlatPlan *plan,
                                uint64_t image_base);

static const char *const FLAT_SYMBOL_NAMES[FLAT_SYMBOL_COUNT] = {
    "__mettle_data_load", "__mettle_data_start", "__mettle_data_end",
    "__mettle_bss_start", "__mettle_bss_end",    "__mettle_heap_start",
    "__mettle_heap_end",  "__mettle_stack_top",  "__mettle_image_start",
    "__mettle_image_end", "__mettle_image_size", "__mettle_entry"};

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

static int flat_base_fits_alignment(const BinaryEmitter *emitter,
                                    uint64_t base, uint64_t most, char *error,
                                    size_t error_size) {
  size_t i;
  for (i = 0; i < emitter->section_count; i++) {
    const BinarySection *section =
        binary_emitter_get_section_const(emitter, i);
    if (!flat_section_is_loadable(section) || section->alignment <= 1) {
      continue;
    }
    if (most && section->alignment > most) {
      flat_fail(error, error_size,
                "a variable is aligned to %zu bytes, and the firmware places "
                "this image on a %llu byte boundary; lower the '@align'",
                section->alignment, (unsigned long long)most);
      return 0;
    }
    if (base % section->alignment) {
      flat_fail(error, error_size,
                "a variable is aligned to %zu bytes, which the image base "
                "0x%llx is not a multiple of; move --image-base to a multiple "
                "of %zu",
                section->alignment, (unsigned long long)base,
                section->alignment);
      return 0;
    }
  }
  return 1;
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

static const BinarySymbol *flat_find_runtime_symbol(
    const BinaryEmitter *emitter, const char *name) {
  char runtime_name[160];
  if ((size_t)snprintf(runtime_name, sizeof(runtime_name), "mettle_efi_%s",
                       name) >= sizeof(runtime_name)) {
    return NULL;
  }
  return flat_find_symbol(emitter, runtime_name);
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
  if (!symbol) {
    symbol = flat_find_runtime_symbol(emitter, relocation->symbol_name);
  }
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
                          error_size) ||
      !flat_base_fits_alignment(emitter, image_base, 0, error, error_size)) {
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
    flat_legacy_symbols(emitter, &plan, image_base);
    flat_image_symbols(emitter, &plan, image_base, entry_symbol);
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

static void flat_image_symbols(const BinaryEmitter *emitter, FlatPlan *plan,
                               uint64_t base, const char *entry_symbol) {
  uint64_t end = base;
  size_t i;
  for (i = 0; i < plan->count; i++) {
    const BinarySection *section =
        binary_emitter_get_section_const(emitter, plan->items[i].section_index);
    if (plan->items[i].address + section->size > end) {
      end = plan->items[i].address + section->size;
    }
  }
  plan->symbols[FLAT_SYMBOL_IMAGE_START] = base;
  plan->symbols[FLAT_SYMBOL_IMAGE_END] = end;
  plan->symbols[FLAT_SYMBOL_IMAGE_SIZE] = end - base;
  plan->symbols[FLAT_SYMBOL_ENTRY] =
      flat_entry_address(emitter, plan, entry_symbol);
  plan->has_symbols = 1;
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
  if (planned) {
    flat_image_symbols(emitter, &plan, flat_layout_code_base(layout),
                       entry_symbol);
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

typedef struct {
  uint64_t text_start;
  uint64_t text_end;
  uint64_t data_start;
  uint64_t data_end;
  uint64_t bss_end;
  uint64_t entry;
} LinkedImageSpans;

static int linked_image_plan(const BinaryEmitter *emitter, uint64_t base,
                             uint64_t first, uint64_t page,
                             const char *entry_symbol, FlatPlan *plan,
                             LinkedImageSpans *spans, char *error,
                             size_t error_size) {
  static const int groups[3][2] = {{0, 1}, {2, 5}, {6, 6}};
  uint64_t cursor = first;
  size_t i;
  int g;
  int rank;
  const BinarySymbol *entry = flat_find_symbol(emitter, entry_symbol);
  if (!entry) {
    flat_fail(error, error_size,
              "the image's entry point '%s' is not defined in this program",
              entry_symbol);
    return 0;
  }
  if (!flat_base_fits_alignment(emitter, base, first ? page : 0, error,
                                error_size)) {
    return 0;
  }
  plan->items = (FlatPlacement *)calloc(emitter->section_count + 1,
                                        sizeof(FlatPlacement));
  if (!plan->items) {
    flat_fail(error, error_size, "out of memory");
    return 0;
  }
  memset(spans, 0, sizeof(*spans));
  for (g = 0; g < 3; g++) {
    uint64_t group_start;
    if (g < 2) {
      cursor = flat_align_up(cursor, page);
    }
    group_start = cursor;
    for (rank = groups[g][0]; rank <= groups[g][1]; rank++) {
      for (i = 0; i < emitter->section_count; i++) {
        const BinarySection *section =
            binary_emitter_get_section_const(emitter, i);
        FlatPlacement *placed;
        if (!flat_section_is_loadable(section) ||
            flat_section_rank(section) != rank) {
          continue;
        }
        cursor = flat_align_up(cursor, section->alignment ? section->alignment
                                                          : 1);
        placed = &plan->items[plan->count++];
        placed->section_index = i;
        placed->file_offset = (size_t)cursor;
        placed->address = base + cursor;
        placed->stored = g < 2;
        cursor += section->size;
      }
    }
    if (g == 0) {
      spans->text_start = group_start;
      spans->text_end = cursor;
    } else if (g == 1) {
      spans->data_start = group_start;
      spans->data_end = cursor;
    } else {
      spans->bss_end = cursor;
    }
  }
  if (spans->data_end == spans->data_start) {
    spans->data_start = spans->data_end = flat_align_up(spans->text_end, page);
  }
  if (spans->bss_end < spans->data_end) {
    spans->bss_end = spans->data_end;
  }
  plan->file_size = (size_t)spans->data_end;
  flat_image_symbols(emitter, plan, base + first, entry_symbol);
  spans->entry = plan->symbols[FLAT_SYMBOL_ENTRY];
  {
    const FlatPlacement *bss_first = NULL;
    for (i = 0; i < plan->count; i++) {
      if (!plan->items[i].stored &&
          (!bss_first || plan->items[i].address < bss_first->address)) {
        bss_first = &plan->items[i];
      }
    }
    plan->symbols[FLAT_SYMBOL_BSS_START] =
        bss_first ? bss_first->address : base + spans->bss_end;
    plan->symbols[FLAT_SYMBOL_BSS_END] = base + spans->bss_end;
    plan->symbols[FLAT_SYMBOL_DATA_START] = base + spans->data_start;
    plan->symbols[FLAT_SYMBOL_DATA_END] = base + spans->data_end;
    plan->symbols[FLAT_SYMBOL_DATA_LOAD] = base + spans->data_start;
    plan->symbols[FLAT_SYMBOL_HEAP_START] = base + spans->bss_end;
    plan->symbols[FLAT_SYMBOL_HEAP_END] = base + spans->bss_end;
    plan->symbols[FLAT_SYMBOL_STACK_TOP] = base + spans->bss_end;
  }
  return 1;
}

static unsigned char *linked_image_bytes(BinaryEmitter *emitter,
                                         const FlatPlan *plan, char *error,
                                         size_t error_size) {
  unsigned char *image =
      (unsigned char *)calloc(plan->file_size ? plan->file_size : 1, 1);
  if (!image) {
    flat_fail(error, error_size, "out of memory");
    return NULL;
  }
  flat_copy_sections(emitter, plan, image);
  if (!flat_apply_relocations(emitter, image, plan, error, error_size)) {
    free(image);
    return NULL;
  }
  return image;
}

static void put16(unsigned char *p, uint32_t v) {
  p[0] = (unsigned char)v;
  p[1] = (unsigned char)(v >> 8);
}

static void put32(unsigned char *p, uint32_t v) {
  put16(p, v & 0xFFFFu);
  put16(p + 2, v >> 16);
}

static void put64(unsigned char *p, uint64_t v) {
  put32(p, (uint32_t)v);
  put32(p + 4, (uint32_t)(v >> 32));
}

static int efi_compare_u32(const void *a, const void *b) {
  uint32_t x = *(const uint32_t *)a & 0x0FFFFFFFu;
  uint32_t y = *(const uint32_t *)b & 0x0FFFFFFFu;
  return x < y ? -1 : x > y;
}

static unsigned char *efi_base_relocations(const BinaryEmitter *emitter,
                                           const FlatPlan *plan,
                                           size_t *size_out, char *error,
                                           size_t error_size) {
  uint32_t *sites = (uint32_t *)malloc(
      (emitter->relocation_count ? emitter->relocation_count : 1) *
      sizeof(uint32_t));
  unsigned char *table;
  size_t count = 0;
  size_t used = 0;
  size_t i = 0;
  if (!sites) {
    flat_fail(error, error_size, "out of memory");
    return NULL;
  }
  for (size_t r = 0; r < emitter->relocation_count; r++) {
    const BinaryRelocation *relocation = &emitter->relocations[r];
    const FlatPlacement *site =
        flat_placement_of(plan, relocation->section_index);
    int layout = flat_layout_symbol_index(relocation->symbol_name);
    uint32_t type;
    if (!site || !site->stored || layout == FLAT_SYMBOL_IMAGE_SIZE) {
      continue;
    }
    if (relocation->kind == BINARY_RELOCATION_ADDR64) {
      type = 10u;
    } else if (relocation->kind == BINARY_RELOCATION_ADDR32NB) {
      type = 3u;
    } else {
      continue;
    }
    sites[count++] =
        (type << 28) | (uint32_t)(site->file_offset + relocation->offset);
  }
  table = (unsigned char *)calloc(count * 4 + 16, 1);
  if (!table) {
    free(sites);
    flat_fail(error, error_size, "out of memory");
    return NULL;
  }
  qsort(sites, count, sizeof(uint32_t), efi_compare_u32);
  while (i < count) {
    uint32_t page = (sites[i] & 0x0FFFFFFFu) & ~0xFFFu;
    size_t block = used;
    size_t entries = 0;
    used += 8;
    while (i < count && ((sites[i] & 0x0FFFFFFFu) & ~0xFFFu) == page) {
      put16(table + used,
            ((sites[i] >> 28) << 12) | ((sites[i] & 0x0FFFFFFFu) & 0xFFFu));
      used += 2;
      entries++;
      i++;
    }
    if (entries % 2) {
      put16(table + used, 0);
      used += 2;
    }
    put32(table + block, page);
    put32(table + block + 4, (uint32_t)(used - block));
  }
  free(sites);
  *size_out = used;
  return table;
}

int binary_emitter_write_efi(BinaryEmitter *emitter, const char *path,
                             uint16_t machine, const char *entry_symbol,
                             char *error, size_t error_size) {
  const uint64_t image_base = 0x10000000ull;
  const uint32_t section_alignment = 0x1000u;
  const uint32_t file_alignment = 0x200u;
  const uint32_t headers_size = 0x400u;
  FlatPlan plan;
  LinkedImageSpans spans;
  unsigned char *image = NULL;
  unsigned char *relocs = NULL;
  unsigned char *file_bytes = NULL;
  size_t relocs_size = 0;
  int result = 0;
  memset(&plan, 0, sizeof(plan));
  if (!emitter || !path) {
    flat_fail(error, error_size, "no emitter or output path");
    return 0;
  }
  if (!linked_image_plan(emitter, image_base, section_alignment,
                         section_alignment, entry_symbol, &plan, &spans,
                         error, error_size) ||
      !(image = linked_image_bytes(emitter, &plan, error, error_size)) ||
      !(relocs = efi_base_relocations(emitter, &plan, &relocs_size, error,
                                      error_size))) {
    goto done;
  }
  {
    uint32_t text_rva = (uint32_t)spans.text_start;
    uint32_t text_size = (uint32_t)(spans.text_end - spans.text_start);
    uint32_t data_rva = (uint32_t)spans.data_start;
    uint32_t data_raw = (uint32_t)(spans.data_end - spans.data_start);
    uint32_t data_virtual = (uint32_t)(spans.bss_end - spans.data_start);
    int has_data = data_virtual > 0;
    int has_relocs = relocs_size > 0;
    uint32_t reloc_rva =
        (uint32_t)flat_align_up(has_data ? spans.bss_end : spans.text_end,
                                section_alignment);
    uint32_t image_size = (uint32_t)flat_align_up(
        has_relocs ? reloc_rva + relocs_size : reloc_rva, section_alignment);
    uint32_t text_raw = (uint32_t)flat_align_up(text_size, file_alignment);
    uint32_t data_file = headers_size + text_raw;
    uint32_t data_raw_aligned =
        (uint32_t)flat_align_up(data_raw, file_alignment);
    uint32_t reloc_file = data_file + data_raw_aligned;
    uint32_t reloc_raw =
        (uint32_t)flat_align_up(relocs_size, file_alignment);
    uint32_t file_size = reloc_file + (has_relocs ? reloc_raw : 0);
    uint16_t section_count =
        (uint16_t)(1 + (has_data ? 1 : 0) + (has_relocs ? 1 : 0));
    unsigned char *h;
    unsigned char *s;
    FILE *out;
    file_bytes = (unsigned char *)calloc(file_size, 1);
    if (!file_bytes) {
      flat_fail(error, error_size, "out of memory");
      goto done;
    }
    h = file_bytes;
    h[0] = 'M';
    h[1] = 'Z';
    put32(h + 0x3C, 0x40);
    h += 0x40;
    memcpy(h, "PE\0\0", 4);
    put16(h + 4, machine);
    put16(h + 6, section_count);
    put16(h + 20, 240);
    put16(h + 22, 0x0022);
    h += 24;
    put16(h + 0, 0x20B);
    h[2] = 14;
    put32(h + 4, text_raw);
    put32(h + 8, (uint32_t)flat_align_up(data_raw, file_alignment) +
                     (has_relocs ? reloc_raw : 0));
    put32(h + 12, data_virtual - data_raw);
    put32(h + 16, (uint32_t)(spans.entry - image_base));
    put32(h + 20, text_rva);
    put64(h + 24, image_base);
    put32(h + 32, section_alignment);
    put32(h + 36, file_alignment);
    put32(h + 56, image_size);
    put32(h + 60, headers_size);
    put16(h + 68, 10);
    put16(h + 70, 0x0160);
    put32(h + 108, 16);
    if (has_relocs) {
      put32(h + 112 + 5 * 8, reloc_rva);
      put32(h + 112 + 5 * 8 + 4, (uint32_t)relocs_size);
    }
    s = h + 240;
    memcpy(s, ".text", 5);
    put32(s + 8, text_size);
    put32(s + 12, text_rva);
    put32(s + 16, text_raw);
    put32(s + 20, headers_size);
    put32(s + 36, 0x60000020u);
    s += 40;
    if (has_data) {
      memcpy(s, ".data", 5);
      put32(s + 8, data_virtual);
      put32(s + 12, data_rva);
      put32(s + 16, data_raw_aligned);
      put32(s + 20, data_raw_aligned ? data_file : 0);
      put32(s + 36, 0xC0000040u);
      s += 40;
    }
    if (has_relocs) {
      memcpy(s, ".reloc", 6);
      put32(s + 8, (uint32_t)relocs_size);
      put32(s + 12, reloc_rva);
      put32(s + 16, reloc_raw);
      put32(s + 20, reloc_file);
      put32(s + 36, 0x42000040u);
      memcpy(file_bytes + reloc_file, relocs, relocs_size);
    }
    memcpy(file_bytes + headers_size, image + text_rva, text_size);
    if (data_raw) {
      memcpy(file_bytes + data_file, image + data_rva, data_raw);
    }
    out = fopen(path, "wb");
    if (!out) {
      flat_fail(error, error_size, "could not open '%s' for writing", path);
      goto done;
    }
    result = fwrite(file_bytes, 1, file_size, out) == file_size;
    fclose(out);
    if (!result) {
      flat_fail(error, error_size, "could not write '%s'", path);
    }
  }
done:
  free(file_bytes);
  free(relocs);
  free(image);
  free(plan.items);
  return result;
}

typedef struct {
  unsigned char *bytes;
  size_t size;
  size_t capacity;
} ElfBuffer;

static size_t elf_buffer_add(ElfBuffer *buffer, const void *data, size_t size) {
  size_t at = buffer->size;
  if (buffer->size + size > buffer->capacity) {
    size_t capacity = buffer->capacity ? buffer->capacity * 2 : 256;
    unsigned char *grown;
    while (capacity < buffer->size + size) {
      capacity *= 2;
    }
    grown = (unsigned char *)realloc(buffer->bytes, capacity);
    if (!grown) {
      return (size_t)-1;
    }
    buffer->bytes = grown;
    buffer->capacity = capacity;
  }
  if (data) {
    memcpy(buffer->bytes + at, data, size);
  } else {
    memset(buffer->bytes + at, 0, size);
  }
  buffer->size += size;
  return at;
}

static int elf_symbol_tables(const BinaryEmitter *emitter, const FlatPlan *plan,
                             const LinkedImageSpans *spans, uint64_t base,
                             ElfBuffer *symtab, ElfBuffer *strtab,
                             size_t *locals) {
  unsigned char entry[24];
  size_t i;
  int pass;
  memset(entry, 0, sizeof(entry));
  if (elf_buffer_add(strtab, "", 1) == (size_t)-1 ||
      elf_buffer_add(symtab, entry, 24) == (size_t)-1) {
    return 0;
  }
  *locals = 1;
  for (pass = 0; pass < 2; pass++) {
    for (i = 0; i < emitter->symbol_count; i++) {
      const BinarySymbol *symbol = &emitter->symbols[i];
      const BinarySection *section;
      const FlatPlacement *placed;
      int global = symbol->binding != BINARY_SYMBOL_LOCAL;
      uint64_t address;
      size_t name;
      uint16_t index;
      if (!symbol->name || !symbol->name[0] ||
          symbol->binding == BINARY_SYMBOL_EXTERNAL || global != pass ||
          symbol->name[0] == '$') {
        continue;
      }
      placed = flat_placement_of(plan, symbol->section_index);
      section =
          binary_emitter_get_section_const(emitter, symbol->section_index);
      if (!placed || !section) {
        continue;
      }
      address = placed->address + symbol->value;
      index = address - base < spans->text_end ? 1
              : address - base < spans->data_end ? 2
                                                  : 3;
      name = elf_buffer_add(strtab, symbol->name, strlen(symbol->name) + 1);
      if (name == (size_t)-1) {
        return 0;
      }
      memset(entry, 0, sizeof(entry));
      put32(entry, (uint32_t)name);
      entry[4] = (unsigned char)((global ? 0x10 : 0x00) |
                                 (section->kind == BINARY_SECTION_TEXT ? 2
                                                                       : 1));
      put16(entry + 6, index);
      put64(entry + 8, address);
      put64(entry + 16, symbol->size);
      if (elf_buffer_add(symtab, entry, 24) == (size_t)-1) {
        return 0;
      }
      if (!pass) {
        (*locals)++;
      }
    }
  }
  return 1;
}

int binary_emitter_write_elf_image(BinaryEmitter *emitter, const char *path,
                                   uint16_t machine, uint64_t base,
                                   const char *entry_symbol, char *error,
                                   size_t error_size) {
  static const char shstr[] =
      "\0.text\0.data\0.bss\0.symtab\0.strtab\0.shstrtab";
  const uint64_t page = 0x1000u;
  FlatPlan plan;
  LinkedImageSpans spans;
  ElfBuffer file = {0};
  ElfBuffer symtab = {0};
  ElfBuffer strtab = {0};
  unsigned char *image = NULL;
  size_t locals = 0;
  int result = 0;
  memset(&plan, 0, sizeof(plan));
  if (!emitter || !path) {
    flat_fail(error, error_size, "no emitter or output path");
    return 0;
  }
  if (base % page) {
    flat_fail(error, error_size,
              "an ELF image loads on a 0x1000 boundary, and 0x%llx is not one",
              (unsigned long long)base);
    return 0;
  }
  if (!linked_image_plan(emitter, base, 0, page, entry_symbol, &plan, &spans,
                         error, error_size) ||
      !(image = linked_image_bytes(emitter, &plan, error, error_size)) ||
      !elf_symbol_tables(emitter, &plan, &spans, base, &symtab, &strtab,
                         &locals)) {
    if (!error || !error[0]) {
      flat_fail(error, error_size, "out of memory");
    }
    goto done;
  }
  {
    unsigned char header[64 + 2 * 56];
    unsigned char sections[7 * 64];
    uint64_t text_offset = page;
    uint64_t data_offset = page + spans.data_start;
    uint64_t text_size = spans.text_end - spans.text_start;
    uint64_t data_size = spans.data_end - spans.data_start;
    uint64_t bss_size = spans.bss_end - spans.data_end;
    uint64_t symtab_offset;
    uint64_t strtab_offset;
    uint64_t shstr_offset;
    uint64_t sections_offset;
    unsigned char *ph;
    unsigned char *sh;
    FILE *out;
    memset(header, 0, sizeof(header));
    memset(sections, 0, sizeof(sections));
    if (elf_buffer_add(&file, NULL, page) == (size_t)-1 ||
        elf_buffer_add(&file, image, (size_t)spans.data_end) == (size_t)-1) {
      flat_fail(error, error_size, "out of memory");
      goto done;
    }
    while (file.size % 8) {
      elf_buffer_add(&file, NULL, 1);
    }
    symtab_offset = elf_buffer_add(&file, symtab.bytes, symtab.size);
    strtab_offset = elf_buffer_add(&file, strtab.bytes, strtab.size);
    shstr_offset = elf_buffer_add(&file, shstr, sizeof(shstr));
    while (file.size % 8) {
      elf_buffer_add(&file, NULL, 1);
    }
    sections_offset = file.size;
    header[0] = 0x7F;
    header[1] = 'E';
    header[2] = 'L';
    header[3] = 'F';
    header[4] = 2;
    header[5] = 1;
    header[6] = 1;
    put16(header + 16, 2);
    put16(header + 18, machine);
    put32(header + 20, 1);
    put64(header + 24, spans.entry);
    put64(header + 32, 64);
    put64(header + 40, sections_offset);
    put16(header + 52, 64);
    put16(header + 54, 56);
    put16(header + 56, 2);
    put16(header + 58, 64);
    put16(header + 60, 7);
    put16(header + 62, 6);
    ph = header + 64;
    put32(ph, 1);
    put32(ph + 4, 5);
    put64(ph + 8, text_offset);
    put64(ph + 16, base);
    put64(ph + 24, base);
    put64(ph + 32, spans.text_end);
    put64(ph + 40, spans.text_end);
    put64(ph + 48, page);
    ph += 56;
    put32(ph, 1);
    put32(ph + 4, 6);
    put64(ph + 8, data_offset);
    put64(ph + 16, base + spans.data_start);
    put64(ph + 24, base + spans.data_start);
    put64(ph + 32, data_size);
    put64(ph + 40, spans.bss_end - spans.data_start);
    put64(ph + 48, page);
    memcpy(file.bytes, header, sizeof(header));
    sh = sections + 64;
    put32(sh, 1);
    put32(sh + 4, 1);
    put64(sh + 8, 6);
    put64(sh + 16, base + spans.text_start);
    put64(sh + 24, text_offset + spans.text_start);
    put64(sh + 32, text_size);
    put64(sh + 48, 16);
    sh += 64;
    put32(sh, 7);
    put32(sh + 4, 1);
    put64(sh + 8, 3);
    put64(sh + 16, base + spans.data_start);
    put64(sh + 24, data_offset);
    put64(sh + 32, data_size);
    put64(sh + 48, 16);
    sh += 64;
    put32(sh, 13);
    put32(sh + 4, 8);
    put64(sh + 8, 3);
    put64(sh + 16, base + spans.data_end);
    put64(sh + 24, data_offset + data_size);
    put64(sh + 32, bss_size);
    put64(sh + 48, 16);
    sh += 64;
    put32(sh, 18);
    put32(sh + 4, 2);
    put64(sh + 24, symtab_offset);
    put64(sh + 32, symtab.size);
    put32(sh + 40, 5);
    put32(sh + 44, (uint32_t)locals);
    put64(sh + 48, 8);
    put64(sh + 56, 24);
    sh += 64;
    put32(sh, 26);
    put32(sh + 4, 3);
    put64(sh + 24, strtab_offset);
    put64(sh + 32, strtab.size);
    put64(sh + 48, 1);
    sh += 64;
    put32(sh, 34);
    put32(sh + 4, 3);
    put64(sh + 24, shstr_offset);
    put64(sh + 32, sizeof(shstr));
    put64(sh + 48, 1);
    if (elf_buffer_add(&file, sections, sizeof(sections)) == (size_t)-1) {
      flat_fail(error, error_size, "out of memory");
      goto done;
    }
    out = fopen(path, "wb");
    if (!out) {
      flat_fail(error, error_size, "could not open '%s' for writing", path);
      goto done;
    }
    result = fwrite(file.bytes, 1, file.size, out) == file.size;
    fclose(out);
    if (!result) {
      flat_fail(error, error_size, "could not write '%s'", path);
    }
  }
done:
  free(file.bytes);
  free(symtab.bytes);
  free(strtab.bytes);
  free(image);
  free(plan.items);
  return result;
}
