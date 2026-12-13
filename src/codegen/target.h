#ifndef METTLE_CODEGEN_TARGET_H
#define METTLE_CODEGEN_TARGET_H

#include "binary_emitter.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  MTLC_TARGET_ARCH_X86_64 = 0,
  MTLC_TARGET_ARCH_X86_32,
  MTLC_TARGET_ARCH_X86_16,
  MTLC_TARGET_ARCH_AARCH64,
  MTLC_TARGET_ARCH_RISCV64,
  MTLC_TARGET_ARCH_RISCV32
} MtlcTargetArch;

typedef enum {
  MTLC_TARGET_OS_WINDOWS = 0,
  MTLC_TARGET_OS_LINUX,
  MTLC_TARGET_OS_NONE,
  MTLC_TARGET_OS_MACOS,
  MTLC_TARGET_OS_UEFI
} MtlcTargetOs;

typedef struct {
  MtlcTargetArch arch;
  MtlcTargetOs os;
  int code_bits;
  BinaryTargetFormat format;
  int freestanding;
  int explicit_triple;
  uint64_t image_base;
  int image_base_set;
  uint64_t section_alignment;
  char triple[64];
  unsigned long long riscv_extensions;
  unsigned riscv_float_abi;
} MtlcTarget;

const MtlcTarget *mtlc_target(void);

int mtlc_target_select(const char *triple, char *error, size_t error_size);

void mtlc_target_set_image_base(uint64_t base);

void mtlc_target_set_riscv_extensions(unsigned long long extensions);

unsigned long long mtlc_target_riscv_extensions(void);
void mtlc_target_set_riscv_float_abi(unsigned flen);
unsigned mtlc_target_riscv_float_abi(void);

const char *mtlc_target_triple_list(void);

int mtlc_target_is_object_capable(const MtlcTarget *target);
int mtlc_target_is_riscv(void);
int mtlc_target_is_bare(const MtlcTarget *target);
int mtlc_target_is_uefi(const MtlcTarget *target);
int mtlc_target_is_riscv_linux(const MtlcTarget *target);

size_t mtlc_target_pointer_bytes(void);

void mtlc_target_enter_interpreter_layout(void);
void mtlc_target_leave_interpreter_layout(void);

#define MTLC_SYSCALL_MAX_ARGUMENTS_SYSV 6
#define MTLC_SYSCALL_MAX_ARGUMENTS_SVC 6
#define MTLC_SYSCALL_MAX_ARGUMENTS_NT 15

int mtlc_target_syscall_max_arguments(const MtlcTarget *target);

MtlcTargetOs mtlc_target_host_os(void);

const char *mtlc_target_os_name(MtlcTargetOs os);

MtlcTargetArch mtlc_target_host_arch(void);

const char *mtlc_target_arch_name(MtlcTargetArch arch);

#define MTLC_TARGET_DESC_MAX_REGS 16
#define MTLC_TARGET_DESC_MAX_NAMES 8

typedef struct {
  char name[64];
  char arch[16];
  char os[16];
  char format[16];
  int pointer_bits;
  int stack_alignment;
  int shadow_space;
  int red_zone;
  char int_args[MTLC_TARGET_DESC_MAX_REGS][8];
  size_t int_arg_count;
  char float_args[MTLC_TARGET_DESC_MAX_REGS][8];
  size_t float_arg_count;
  char indirect_return[8];
  int separate_classes;
  int widths[MTLC_TARGET_DESC_MAX_NAMES];
  size_t width_count;
  int vector_width;
  char address_spaces[MTLC_TARGET_DESC_MAX_NAMES][16];
  size_t address_space_count;
  int cost_op;
  int cost_load;
  int cost_store;
  int cost_branch;
  int cost_multiply;
  int cost_multiply_float;
  int cost_divide;
  int cost_divide_float;
  int cost_call;
  int cost_allocate;
  int bus_masters;
  int bus_wait;
  int subgroup_width;
  int shared_memory_banks;
  int shared_bank_bytes;
  int described_convention;
} MtlcTargetDescription;

int mtlc_target_description_of(const char *triple, MtlcTargetDescription *out,
                               char *error, size_t error_size);

int mtlc_target_describe(const MtlcTargetDescription *description, char *error,
                         size_t error_size);

const MtlcTargetDescription *mtlc_target_current_description(void);

void mtlc_target_print_description(FILE *out,
                                   const MtlcTargetDescription *description);

#ifdef __cplusplus
}
#endif

#endif
