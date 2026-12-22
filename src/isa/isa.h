#ifndef METTLE_ISA_H
#define METTLE_ISA_H

#include "ir/ir.h"
#include "parser/ast.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define ISA_MAX_INSNS 512
#define ISA_MAX_OPERANDS 8
#define ISA_MAX_WORDS 8
#define ISA_MAX_SLICES 16
#define ISA_MAX_CLASSES 4
#define ISA_MAX_NAMED 4
#define ISA_MAX_NAMES 64
#define ISA_MAX_ALIASES 256
#define ISA_MAX_DEVICES 16
#define ISA_MAX_LIST 32
#define ISA_NAME 64
#define ISA_TEXT 160

typedef enum {
  ISA_OPERAND_REG = 0,
  ISA_OPERAND_IMM,
  ISA_OPERAND_PCREL,
  ISA_OPERAND_NAMED
} IsaOperandKind;

typedef struct {
  int word;
  int word_lo;
  int value_lo;
  int width;
} IsaSlice;

typedef struct {
  char name[ISA_NAME];
  char type_name[ISA_NAME];
  IsaOperandKind kind;
  int reg_class;
  int named;
  int is_signed;
  int type_bits;
  int low_zero;
  int value_bits;
  IsaSlice slices[ISA_MAX_SLICES];
  size_t slice_count;
} IsaOperand;

#define ISA_MAX_FIELDS 32

typedef struct {
  int known;
  int can_trap;
  unsigned operand_defs;
  unsigned operand_uses;
  uint64_t implicit_defs[ISA_MAX_CLASSES];
  uint64_t implicit_uses[ISA_MAX_CLASSES];
  uint32_t field_defs;
  uint32_t field_uses;
  int branches;
  int conditional;
  int loads;
  int stores;
  int halts;
  int traps;
  int undecided;
} IsaEffects;

typedef struct {
  char name[ISA_NAME];
  char function[ISA_NAME];
  char syntax[ISA_TEXT];
  IsaEffects effects;
  long long cycles;
  int delay;
  int word_count;
  int word_bits[ISA_MAX_WORDS];
  uint64_t mask[ISA_MAX_WORDS];
  uint64_t value[ISA_MAX_WORDS];
  size_t length;
  IsaOperand operands[ISA_MAX_OPERANDS];
  size_t operand_count;
  SourceLocation location;
} IsaInsn;

typedef struct {
  char type_name[ISA_NAME];
  char field[ISA_NAME];
  int count;
  int element_bits;
  char names[ISA_MAX_NAMES][16];
} IsaRegClass;

typedef struct {
  char type_name[ISA_NAME];
  int count;
  char names[ISA_MAX_NAMES][16];
} IsaNamed;

typedef struct {
  char form[ISA_TEXT];
  char means[ISA_TEXT];
  size_t insn;
} IsaAlias;

typedef struct {
  char function[ISA_NAME];
  uint64_t base;
  uint64_t size;
  SourceLocation location;
} IsaDevice;

typedef struct {
  char text[ISA_MAX_LIST][16];
  size_t count;
} IsaNameList;

typedef struct {
  char name[ISA_NAME];
  char constant[ISA_NAME];
  char state[ISA_NAME];
  char pc_field[ISA_NAME];
  int pc_bits;
  char memory_field[ISA_NAME];
  int word_bits;
  int big_endian;
  IsaRegClass classes[ISA_MAX_CLASSES];
  size_t class_count;
  IsaNamed named[ISA_MAX_NAMED];
  size_t named_count;
  IsaAlias aliases[ISA_MAX_ALIASES];
  size_t alias_count;
  char stack_pointer[16];
  char link_register[16];
  IsaNameList int_args;
  IsaNameList int_results;
  IsaNameList callee_saved;
  IsaNameList reserved;
  long long stack_alignment;
  uint64_t ram_base;
  uint64_t ram_bytes;
  uint64_t load_address;
  uint64_t reset;
  long long elf_machine;
  IsaInsn insns[ISA_MAX_INSNS];
  size_t insn_count;
  IsaDevice devices[ISA_MAX_DEVICES];
  size_t device_count;
  size_t max_length;
  char fields[ISA_MAX_FIELDS][ISA_NAME];
  size_t field_offset[ISA_MAX_FIELDS];
  size_t field_size[ISA_MAX_FIELDS];
  size_t field_count;
  int pc_index;
  size_t class_offset[ISA_MAX_CLASSES];
  size_t state_size;
  SourceLocation location;
} IsaDesc;

typedef struct {
  char message[512];
  SourceLocation where;
  char code[8];
} IsaError;

int isa_program_describes(const ASTNode *program);

int isa_desc_read(const ASTNode *program, IsaDesc *out, IsaError *error);

void isa_desc_print(FILE *out, const IsaDesc *desc);

const IsaInsn *isa_find(const IsaDesc *desc, const char *name);

int isa_encode(const IsaDesc *desc, const IsaInsn *insn,
               const int64_t *values, uint64_t address, unsigned char *out,
               char *error, size_t error_size);

int isa_decode(const IsaDesc *desc, const unsigned char *bytes, size_t length,
               uint64_t address, const IsaInsn **out, int64_t *values);

int isa_operand_fits(const IsaOperand *operand, int64_t relative);

int64_t isa_operand_min(const IsaOperand *operand);
int64_t isa_operand_max(const IsaOperand *operand);

int isa_reg_index(const IsaDesc *desc, int reg_class, const char *name);
const char *isa_reg_name(const IsaDesc *desc, int reg_class, int index,
                         char *buffer, size_t size);
int isa_named_index(const IsaDesc *desc, int named, const char *name);

int isa_format(const IsaDesc *desc, const IsaInsn *insn,
               const int64_t *values, uint64_t address, int use_aliases,
               char *buffer, size_t size);

typedef struct {
  unsigned char *bytes;
  size_t length;
  size_t capacity;
  uint64_t origin;
} IsaImage;

int isa_assemble(const IsaDesc *desc, const char *path, const char *text,
                 uint64_t origin, IsaImage *image, IsaError *error);

void isa_image_free(IsaImage *image);

int isa_write_elf(const IsaDesc *desc, const IsaImage *image,
                  const char *path, char *error, size_t error_size);

int isa_emulator_source(const IsaDesc *desc, const char *isa_path,
                        FILE *out);

int isa_effects(IsaDesc *desc, IRProgram *program, IsaError *error);

void isa_effects_print(FILE *out, const IsaDesc *desc);

int isa_command_run(const char *verb, int argc, char **argv,
                    const ASTNode *program, IRProgram *ir_program,
                    const char *isa_path, const char *self_path);

#endif
