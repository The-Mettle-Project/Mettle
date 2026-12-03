#ifndef CODEGEN_BINARY_RISCV_IR_H
#define CODEGEN_BINARY_RISCV_IR_H

#include "codegen/flat_emitter.h"
#include "ir/ir.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

int riscv_ir_write_flat(const IRProgram *prog, const char *path,
                        uint64_t image_base, int xlen, char *error,
                        size_t error_capacity);

void riscv_image_set(const char *elf_path, int lines);
const char *riscv_image_elf(void);
int riscv_image_lines(void);
void riscv_image_set_crash(int on);
int riscv_image_crash(void);
void riscv_image_set_crash_level(int table, int check_trap, const char *map);
int riscv_image_crash_table(void);
int riscv_image_check_trap(void);
const char *riscv_image_crash_map(void);
void riscv_image_set_stack_map(const char *path);
const char *riscv_image_stack_map(void);
int riscv_crash_decode(const char *image, FILE *in, FILE *out);
int riscv_image_annotate(const char *path, char *error, size_t error_size);

int riscv_ir_write_flat_layout(const IRProgram *prog, const char *path,
                               const FlatLayout *layout, int xlen, char *error,
                               size_t error_capacity);

typedef struct {
  int library;
  int export_all;
  const char *const *roots;
  size_t root_count;
  const char *const *runtime_sources;
  size_t runtime_source_count;
  const char *shared_root;
  const char *const *c_names;
  size_t c_name_count;
  int split;
} RiscvObjectRequest;

const char *riscv_ir_c_alias(const char *name);

int riscv_ir_write_object(const IRProgram *prog, const char *path, int xlen,
                          const RiscvObjectRequest *request, char *error,
                          size_t error_capacity);

int riscv_abi_adapt(IRProgram *prog, int xlen, uint64_t extensions,
                    unsigned flen, char *error, size_t error_capacity);
int riscv_float_regs_note(const IRProgram *prog, int xlen,
                          uint64_t extensions);

typedef int (*RiscvVectorGate)(const IRFunction *function,
                               const IRInstruction *instruction);
RiscvVectorGate riscv_vector_gate(int xlen);
typedef int (*RiscvSelfInlineGate)(const IRFunction *function, int depth);
RiscvSelfInlineGate riscv_self_inline_gate(int xlen);
const char *riscv_vector_why(void);
int riscv_ir_vector_calls(IRProgram *prog, int xlen);
int riscv_ir_float_not(IRProgram *program);
void riscv_set_dynamic_round(int on);
const char *riscv_ir_vector_error(void);

int riscv_ir_zero_locals(IRProgram *prog, int xlen);
int riscv_ir_bulk_loops(IRProgram *prog, int xlen);

size_t riscv_ir_call_aliases(const char *name, const char **out,
                             size_t capacity);

size_t riscv_ir_call_only_aliases(const char *name, const char **out,
                                  size_t capacity);

#endif
