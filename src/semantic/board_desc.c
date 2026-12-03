#include "board_desc.h"

#include <stdio.h>
#include <string.h>

typedef enum {
  BOARD_FIELD_TEXT = 0,
  BOARD_FIELD_NUMBER,
  BOARD_FIELD_WIDTHS,
  BOARD_FIELD_WORDS,
  BOARD_FIELD_ISA,
  BOARD_FIELD_ISA_MAX
} BoardFieldKind;

typedef struct {
  const char *name;
  BoardFieldKind kind;
  size_t offset;
  size_t capacity;
  int required;
} BoardField;

#define BOARD_MEMBER(m) offsetof(MtlcBoardDescription, m)
#define BOARD_SIZE(m) sizeof(((MtlcBoardDescription *)0)->m)

static const BoardField BOARD_FIELDS[] = {
    {"name", BOARD_FIELD_TEXT, BOARD_MEMBER(name), BOARD_SIZE(name), 1},
    {"widths", BOARD_FIELD_WIDTHS, 0, 0, 0},
    {"load_base", BOARD_FIELD_NUMBER, BOARD_MEMBER(load_base), 0, 1},
    {"ram_base", BOARD_FIELD_NUMBER, BOARD_MEMBER(ram_base), 0, 1},
    {"ram_size", BOARD_FIELD_NUMBER, BOARD_MEMBER(ram_size), 0, 1},
    {"stack_size", BOARD_FIELD_NUMBER, BOARD_MEMBER(stack_size), 0, 0},
    {"container", BOARD_FIELD_TEXT, BOARD_MEMBER(container),
     BOARD_SIZE(container), 0},
    {"header", BOARD_FIELD_WORDS, 0, 0, 0},
    {"header_entry_word", BOARD_FIELD_NUMBER, BOARD_MEMBER(header_entry_word),
     0, 0},
    {"header_stack_word", BOARD_FIELD_NUMBER, BOARD_MEMBER(header_stack_word),
     0, 0},
    {"read_base", BOARD_FIELD_NUMBER, BOARD_MEMBER(read_base), 0, 0},
    {"uf2_family", BOARD_FIELD_NUMBER, BOARD_MEMBER(uf2_family), 0, 0},
    {"isa", BOARD_FIELD_ISA, 0, 0, 0},
    {"isa_max", BOARD_FIELD_ISA_MAX, 0, 0, 0},
    {"privilege", BOARD_FIELD_TEXT, BOARD_MEMBER(privilege),
     BOARD_SIZE(privilege), 0},
    {"rv32_base", BOARD_FIELD_NUMBER, BOARD_MEMBER(rv32_base), 0, 0},
    {"chip", BOARD_FIELD_TEXT, BOARD_MEMBER(chip), BOARD_SIZE(chip), 0},
    {"core", BOARD_FIELD_TEXT, BOARD_MEMBER(core), BOARD_SIZE(core), 0},
    {"harts", BOARD_FIELD_NUMBER, BOARD_MEMBER(harts), 0, 0},
    {"flash_size", BOARD_FIELD_NUMBER, BOARD_MEMBER(flash_size), 0, 0},
    {"crash_report", BOARD_FIELD_TEXT, BOARD_MEMBER(crash_report),
     BOARD_SIZE(crash_report), 0},
    {"trap_align", BOARD_FIELD_NUMBER, BOARD_MEMBER(trap_align), 0, 0},
};

#define BOARD_FIELD_COUNT (sizeof(BOARD_FIELDS) / sizeof(BOARD_FIELDS[0]))

static int board_number(const ASTNode *node, uint64_t *out) {
  const NumberLiteral *literal;
  if (!node || node->type != AST_NUMBER_LITERAL || !node->data) {
    return 0;
  }
  literal = (const NumberLiteral *)node->data;
  if (literal->is_float || literal->int_value < 0) {
    return 0;
  }
  *out = (uint64_t)literal->int_value;
  return 1;
}

static int board_text(const ASTNode *node, char *slot, size_t capacity,
                      const char *field, char *error, size_t error_size) {
  const char *text = NULL;
  if (node && node->type == AST_STRING_LITERAL && node->data) {
    text = ((const StringLiteral *)node->data)->value;
  }
  if (!text) {
    snprintf(error, error_size, "`%s` must be a string literal", field);
    return 0;
  }
  if (strlen(text) >= capacity) {
    snprintf(error, error_size, "`%s` is longer than %zu characters", field,
             capacity - 1);
    return 0;
  }
  snprintf(slot, capacity, "%s", text);
  return 1;
}

static int board_widths(const ASTNode *node, MtlcBoardDescription *out,
                        char *error, size_t error_size) {
  const AggregateLiteral *list = NULL;
  size_t i;
  if (node && node->type == AST_AGGREGATE_LITERAL && node->data &&
      !((const AggregateLiteral *)node->data)->is_struct) {
    list = (const AggregateLiteral *)node->data;
  }
  if (!list || list->element_count == 0 ||
      list->element_count > MTLC_BOARD_DESC_MAX_WIDTHS) {
    snprintf(error, error_size,
             "`widths` must list the RISC-V widths the board runs, 32 and "
             "or 64");
    return 0;
  }
  out->width_count = 0;
  for (i = 0; i < list->element_count; i++) {
    uint64_t width = 0;
    if (!board_number(list->elements[i], &width) ||
        (width != 32 && width != 64)) {
      snprintf(error, error_size, "every width must be 32 or 64");
      return 0;
    }
    out->widths[out->width_count++] = (int)width;
  }
  return 1;
}

static int board_words(const ASTNode *node, MtlcBoardDescription *out,
                       char *error, size_t error_size) {
  const AggregateLiteral *list = NULL;
  size_t i;
  if (node && node->type == AST_AGGREGATE_LITERAL && node->data &&
      !((const AggregateLiteral *)node->data)->is_struct) {
    list = (const AggregateLiteral *)node->data;
  }
  if (!list || list->element_count == 0 ||
      list->element_count > MTLC_BOARD_DESC_MAX_HEADER_WORDS) {
    snprintf(error, error_size,
             "`header` must list between 1 and %d 32-bit words",
             MTLC_BOARD_DESC_MAX_HEADER_WORDS);
    return 0;
  }
  for (i = 0; i < list->element_count; i++) {
    uint64_t word = 0;
    if (!board_number(list->elements[i], &word) || word > 0xFFFFFFFFu) {
      snprintf(error, error_size,
               "every word of `header` must be an integer literal that fits "
               "in 32 bits");
      return 0;
    }
    out->header[i] = (uint32_t)word;
  }
  out->header_count = list->element_count;
  return 1;
}

static int board_isa_width(const char *text) {
  if (strncmp(text, "rv32", 4) == 0) {
    return 32;
  }
  return strncmp(text, "rv64", 4) == 0 ? 64 : 0;
}

static const char *board_isa_in(char (*isa)[MTLC_BOARD_DESC_ISA_TEXT],
                                size_t count, int xlen) {
  size_t i;
  for (i = 0; i < count; i++) {
    if (board_isa_width(isa[i]) == xlen) {
      return isa[i];
    }
  }
  return NULL;
}

static int board_isa(const ASTNode *node, const char *name,
                     char (*isa)[MTLC_BOARD_DESC_ISA_TEXT], size_t *count,
                     char *error, size_t error_size) {
  const AggregateLiteral *list = NULL;
  size_t i;
  if (node && node->type == AST_AGGREGATE_LITERAL && node->data &&
      !((const AggregateLiteral *)node->data)->is_struct) {
    list = (const AggregateLiteral *)node->data;
  }
  if (!list || list->element_count == 0 ||
      list->element_count > MTLC_BOARD_DESC_MAX_WIDTHS) {
    snprintf(error, error_size,
             "`%s` must list one ISA string per width the board runs, e.g. "
             "[\"rv32imac\"]",
             name);
    return 0;
  }
  *count = 0;
  for (i = 0; i < list->element_count; i++) {
    char *slot = isa[*count];
    if (!board_text(list->elements[i], slot, MTLC_BOARD_DESC_ISA_TEXT, name,
                    error, error_size)) {
      return 0;
    }
    if (!board_isa_width(slot) ||
        board_isa_in(isa, *count, board_isa_width(slot))) {
      snprintf(error, error_size,
               "every `%s` string starts with rv32 or rv64, at most one per "
               "width",
               name);
      return 0;
    }
    (*count)++;
  }
  return 1;
}

static int board_field(const BoardField *field, const ASTNode *value,
                       MtlcBoardDescription *out, char *error,
                       size_t error_size) {
  char *slot = (char *)out + field->offset;
  switch (field->kind) {
  case BOARD_FIELD_TEXT:
    return board_text(value, slot, field->capacity, field->name, error,
                      error_size);
  case BOARD_FIELD_NUMBER:
    if (!board_number(value, (uint64_t *)(void *)slot)) {
      snprintf(error, error_size,
               "`%s` must be a non-negative integer literal", field->name);
      return 0;
    }
    return 1;
  case BOARD_FIELD_WORDS:
    return board_words(value, out, error, error_size);
  case BOARD_FIELD_ISA:
    return board_isa(value, "isa", out->isa, &out->isa_count, error,
                     error_size);
  case BOARD_FIELD_ISA_MAX:
    return board_isa(value, "isa_max", out->isa_max, &out->isa_max_count,
                     error, error_size);
  default:
    return board_widths(value, out, error, error_size);
  }
}

static int board_find_field(const char *name) {
  size_t i;
  for (i = 0; name && i < BOARD_FIELD_COUNT; i++) {
    if (strcmp(name, BOARD_FIELDS[i].name) == 0) {
      return (int)i;
    }
  }
  return -1;
}

static int board_read_fields(const AggregateLiteral *literal,
                             MtlcBoardDescription *out, unsigned *seen,
                             char *error, size_t error_size) {
  size_t i;
  for (i = 0; i < literal->element_count; i++) {
    const char *name = literal->field_names ? literal->field_names[i] : NULL;
    int index = board_find_field(name);
    if (index < 0) {
      snprintf(error, error_size,
               name ? "BoardDesc has no field `%s`"
                    : "every element of a BoardDesc names a field%s",
               name ? name : "");
      return 0;
    }
    if (!board_field(&BOARD_FIELDS[index], literal->elements[i], out, error,
                     error_size)) {
      return 0;
    }
    *seen |= 1u << index;
  }
  for (i = 0; i < BOARD_FIELD_COUNT; i++) {
    if (BOARD_FIELDS[i].required && !(*seen & (1u << i))) {
      snprintf(error, error_size, "the description does not give `%s`",
               BOARD_FIELDS[i].name);
      return 0;
    }
  }
  return 1;
}

int board_desc_is_supervisor(const MtlcBoardDescription *board) {
  return board && strcmp(board->privilege, "supervisor") == 0;
}

int board_desc_is_uf2(const MtlcBoardDescription *board) {
  return board && strcmp(board->container, "uf2") == 0;
}

static int board_check_container(const MtlcBoardDescription *board,
                                 char *error, size_t error_size) {
  int uf2 = board_desc_is_uf2(board);
  if (!uf2 && strcmp(board->container, "raw") != 0) {
    snprintf(error, error_size,
             "container \"%s\" is not one this compiler writes; it writes "
             "\"raw\" and \"uf2\"",
             board->container);
    return 0;
  }
  if (uf2 != (board->uf2_family != MTLC_BOARD_DESC_NONE)) {
    snprintf(error, error_size,
             uf2 ? "a \"uf2\" container needs `uf2_family`"
                 : "`uf2_family` is only for the \"uf2\" container");
    return 0;
  }
  if (uf2 && (board->uf2_family > 0xFFFFFFFFu || board->load_base % 256 ||
              board->load_base > 0xFFFFFFFFu)) {
    snprintf(error, error_size,
             "a \"uf2\" board's `uf2_family` must fit in 32 bits and its "
             "`load_base` must be a 32-bit address on a 256-byte boundary");
    return 0;
  }
  return 1;
}

static int board_check_slot(uint64_t slot, size_t count) {
  return slot == MTLC_BOARD_DESC_NONE || slot < count;
}

static int board_check_header(const MtlcBoardDescription *board, char *error,
                              size_t error_size) {
  if (!board_check_slot(board->header_entry_word, board->header_count) ||
      !board_check_slot(board->header_stack_word, board->header_count)) {
    snprintf(error, error_size,
             "`header_entry_word` and `header_stack_word` must each name a "
             "word of `header`, counting from 0");
    return 0;
  }
  if (board->read_base != MTLC_BOARD_DESC_NONE &&
      (board->read_base % 16 || board->read_base == board->load_base ||
       (board->load_base >= board->ram_base &&
        board->load_base - board->ram_base < board->ram_size))) {
    snprintf(error, error_size,
             "`read_base` must be a multiple of 16 other than `load_base`, "
             "on a board whose image is not loaded into its RAM");
    return 0;
  }
  return 1;
}

static int board_check_isa(const MtlcBoardDescription *board, char *error,
                           size_t error_size) {
  size_t i;
  for (i = 0; i < board->isa_count; i++) {
    if (!board_desc_allows_width(board, board_isa_width(board->isa[i]))) {
      snprintf(error, error_size,
               "`isa` names \"%s\", a width `widths` does not list",
               board->isa[i]);
      return 0;
    }
  }
  return 1;
}

static int board_check_names(const MtlcBoardDescription *board, char *error,
                             size_t error_size) {
  size_t i;
  for (i = 0; board->chip[i]; i++) {
    char c = board->chip[i];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
          c == '_')) {
      snprintf(error, error_size,
               "`chip` is written in lower case letters, digits, '-' and "
               "'_', e.g. \"rp2350\"");
      return 0;
    }
  }
  if (strcmp(board->core, "generic") != 0 &&
      strcmp(board->core, "hazard3") != 0) {
    snprintf(error, error_size,
             "`core` \"%s\" is not a core this compiler models; the cores "
             "are \"generic\" and \"hazard3\"",
             board->core);
    return 0;
  }
  if (board->harts == 0) {
    snprintf(error, error_size,
             "`harts` counts the harts that run the start-up; it must be at "
             "least 1");
    return 0;
  }
  if (board->crash_report[0] && strcmp(board->crash_report, "full") != 0 &&
      strcmp(board->crash_report, "addresses") != 0 &&
      strcmp(board->crash_report, "trap") != 0) {
    snprintf(error, error_size,
             "`crash_report` must be \"full\", \"addresses\" or \"trap\"");
    return 0;
  }
  if (board->trap_align != 0 &&
      (board->trap_align < 4 || board->trap_align > 256 ||
       (board->trap_align & (board->trap_align - 1)) != 0)) {
    snprintf(error, error_size,
             "`trap_align` is the alignment the chip needs for its trap "
             "vector table: a power of two from 4 to 256");
    return 0;
  }
  return 1;
}

static int board_check(const MtlcBoardDescription *board, char *error,
                       size_t error_size) {
  if (!board_check_names(board, error, error_size) ||
      !board_check_container(board, error, error_size) ||
      !board_check_header(board, error, error_size) ||
      !board_check_isa(board, error, error_size)) {
    return 0;
  }
  if (board->ram_size == 0 ||
      board->ram_base + board->ram_size < board->ram_base) {
    snprintf(error, error_size, "`ram_size` must be above zero and the RAM "
                                "must end below the top of the address space");
    return 0;
  }
  if ((board->load_base | board->ram_base | board->ram_size |
       board->stack_size) % 16) {
    snprintf(error, error_size,
             "`load_base`, `ram_base`, `ram_size` and `stack_size` must each "
             "be a multiple of 16");
    return 0;
  }
  if (strcmp(board->privilege, "machine") != 0 &&
      strcmp(board->privilege, "supervisor") != 0) {
    snprintf(error, error_size,
             "`privilege` must be \"machine\" or \"supervisor\"");
    return 0;
  }
  if (board->rv32_base != MTLC_BOARD_DESC_NONE &&
      (board->rv32_base % 16 || board->rv32_base < board->ram_base ||
       board->rv32_base - board->ram_base >=
           board->ram_size - board->stack_size)) {
    snprintf(error, error_size,
             "`rv32_base` must be a multiple of 16 inside the RAM, below the "
             "stack");
    return 0;
  }
  if (board->stack_size == 0 || board->stack_size >= board->ram_size) {
    snprintf(error, error_size,
             "`stack_size` must be above zero and below `ram_size`");
    return 0;
  }
  return 1;
}

static void board_defaults(MtlcBoardDescription *out) {
  memset(out, 0, sizeof(*out));
  out->widths[0] = 32;
  out->widths[1] = 64;
  out->width_count = 2;
  out->stack_size = 4096;
  snprintf(out->container, sizeof(out->container), "raw");
  out->header_entry_word = MTLC_BOARD_DESC_NONE;
  out->header_stack_word = MTLC_BOARD_DESC_NONE;
  out->read_base = MTLC_BOARD_DESC_NONE;
  out->uf2_family = MTLC_BOARD_DESC_NONE;
  out->rv32_base = MTLC_BOARD_DESC_NONE;
  snprintf(out->privilege, sizeof(out->privilege), "machine");
  snprintf(out->core, sizeof(out->core), "generic");
  out->harts = MTLC_BOARD_DESC_NONE;
  out->flash_size = MTLC_BOARD_DESC_NONE;
}

static const AggregateLiteral *board_literal(const ASTNode *decl) {
  const VarDeclaration *var;
  size_t length;
  if (!decl || decl->type != AST_VAR_DECLARATION || !decl->data) {
    return NULL;
  }
  var = (const VarDeclaration *)decl->data;
  length = var->type_name ? strlen(var->type_name) : 0;
  if (!var->is_const || length < 9 ||
      strcmp(var->type_name + length - 9, "BoardDesc") != 0 ||
      (length > 9 && var->type_name[length - 10] != '.')) {
    return NULL;
  }
  if (!var->initializer || var->initializer->type != AST_AGGREGATE_LITERAL ||
      !var->initializer->data ||
      !((const AggregateLiteral *)var->initializer->data)->is_struct) {
    return NULL;
  }
  return (const AggregateLiteral *)var->initializer->data;
}

int board_desc_read(ASTNode *program, MtlcBoardDescription *out, char *error,
                    size_t error_size) {
  Program *prog;
  size_t i;
  if (!program || program->type != AST_PROGRAM || !out || !error) {
    return 0;
  }
  prog = (Program *)program->data;
  for (i = 0; prog && i < prog->declaration_count; i++) {
    const AggregateLiteral *literal = board_literal(prog->declarations[i]);
    unsigned seen = 0;
    if (!literal) {
      continue;
    }
    board_defaults(out);
    return board_read_fields(literal, out, &seen, error, error_size) &&
           board_check(out, error, error_size);
  }
  snprintf(error, error_size,
           "no `const NAME: BoardDesc = { ... }` in the board module; import "
           "\"std/board_desc\" and declare one");
  return 0;
}

int board_desc_allows_width(const MtlcBoardDescription *board, int xlen) {
  size_t i;
  for (i = 0; board && i < board->width_count; i++) {
    if (board->widths[i] == xlen) {
      return 1;
    }
  }
  return 0;
}

const char *board_desc_isa_for(const MtlcBoardDescription *board, int xlen) {
  return board ? board_isa_in((char(*)[MTLC_BOARD_DESC_ISA_TEXT])board->isa,
                              board->isa_count, xlen)
               : NULL;
}

const char *board_desc_isa_max_for(const MtlcBoardDescription *board,
                                   int xlen) {
  const char *max =
      board ? board_isa_in((char(*)[MTLC_BOARD_DESC_ISA_TEXT])board->isa_max,
                           board->isa_max_count, xlen)
            : NULL;
  return max ? max : board_desc_isa_for(board, xlen);
}

int board_desc_one_hart(const MtlcBoardDescription *board) {
  return board && board->harts == 1;
}
