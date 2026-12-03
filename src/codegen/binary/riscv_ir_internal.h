#ifndef CODEGEN_BINARY_RISCV_IR_INTERNAL_H
#define CODEGEN_BINARY_RISCV_IR_INTERNAL_H

#include "codegen/binary/riscv.h"
#include "codegen/binary/riscv_emit.h"
#include "codegen/binary/riscv_ir.h"
#include "codegen/binary_emitter.h"
#include "ir/ir.h"

#include <stddef.h>
#include <stdint.h>

#define RV_AUX RISCV_T0
#define RV_X RISCV_T1
#define RV_Y RISCV_T2
#define RV_P (rm_e() ? RISCV_RA : RISCV_T3)
#define RV_Q (rm_e() ? RISCV_S1 : RISCV_T4)

#define RV_SLOT 8
#define RV_NO_REG (-1)
#define RV_XL RV_X
#define RV_XH RISCV_A1
#define RV_YL RV_Y
#define RV_YH RISCV_A3
#define RV_S1 RISCV_A4
#define RV_S2 RISCV_A5
#define RV_S3 (rm_e() ? RISCV_A2 : RISCV_A6)

#define RV_CHECK_NULL "mettle_check_null"
#define RV_CHECK_BOUNDS "mettle_check_bounds"
#define RV_CHECK_DIVIDE "mettle_check_divide"
#define RV_UDIV_NAME "__mettle_rv32_udivmod64"
#define RV_SDIV_NAME "__mettle_rv32_divmod64"
#define RV_UDIV_FRAME 16
int rm_e(void);

#define RV_COPY_NAME "__mettle_rv_copy"
#define RV_FILL_NAME "__mettle_rv_fill"
#define RV_MOVE_NAME "__mettle_rv_move"
#define RV_KEEP_FILL_NAME "__mettle_rv_keep_fill"
#define RV_KEEP_COPY_NAME "__mettle_rv_keep_copy"
#define RV_KEEP_BEGIN "__mettle_rv_keep_begin"
#define RV_KEEP_ARG "__mettle_rv_keep_arg"
#define RV_KEEP_ARGS 3

typedef struct {
  const char **keys;
  int *values;
  size_t capacity;
  size_t count;
} RvMap;

int rv_map_init(RvMap *map, size_t expected);
void rv_map_free(RvMap *map);
int rv_map_get(const RvMap *map, const char *key, int *value);
int rv_map_put(RvMap *map, const char *key, int value);

typedef enum {
  RV_VAL_TEMP = 0,
  RV_VAL_LOCAL,
  RV_VAL_PARAM,
  RV_VAL_GLOBAL,
  RV_VAL_CONST,
  RV_VAL_FUNC
} RvValKind;

typedef struct {
  const char *name;
  RvValKind kind;
  int offset;
  int size;
  int uses;
  int home;
  int home_hi;
  const MtlcType *type;
  const IRModuleSymbol *symbol;
} RvValue;

typedef struct {
  const IRFunction *fn;
  const IRModuleSymbol *symbol;
  int label;
  int reachable;
  int mir_done;
  int mir_bytes;
  unsigned mir_writes;
  int mir_stack;
  int mir_leaf;
  int floats;
  int vsave;
  uint32_t key_hash;
  int key_count;
  int mir_noreturn;
  unsigned mir_writes_real;
  int asm_state;
  int asm_opaque;
  int asm_named;
  unsigned asm_writes;
  unsigned asm_names;
  unsigned asm_inline_writes;
  int asm_size;
  int asm_sites;
  int asm_plain;
  char *asm_inline;
  size_t alt;
  int is_alt;
  int64_t mir_weight;
  unsigned char debug_known;
  uint64_t debug_dead;
  int64_t debug_value[8];
  int debug_slots;
  int debug_body;
  int debug_end;
  size_t debug_count;
  const char **debug_names;
  int *debug_offsets;
  int *param_align;
  size_t param_root;
  size_t debug_def_first;
} RvFnInfo;

typedef struct {
  const char *name;
  size_t length;
  unsigned char kind;
  unsigned char op;
  unsigned char narrow;
  unsigned char optional;
  unsigned char half;
  int64_t imm;
  size_t group;
  const RvFnInfo *owner;
} RvDebugDef;

size_t rm_dbg_base(const char *name);

typedef struct {
  const IRModuleSymbol *symbol;
  int referenced;
  int placed;
  size_t section;
  size_t offset;
} RvGlobalInfo;

typedef struct RvFunc RvFunc;

typedef struct {
  int (*binary)(RvFunc *f, const IRInstruction *in);
  int (*unary)(RvFunc *f, const IRInstruction *in);
  int (*cast)(RvFunc *f, const IRInstruction *in);
  int (*select)(RvFunc *f, const IRInstruction *in);
  int (*load)(RvFunc *f, const IRInstruction *in);
  int (*store)(RvFunc *f, const IRInstruction *in);
  int (*assign)(RvFunc *f, const IRInstruction *in);
  int (*branch)(RvFunc *f, const IRInstruction *in);
  int (*ret)(RvFunc *f, const IRInstruction *in);
  int (*call)(RvFunc *f, const IRInstruction *in, size_t index);
  int (*fuse)(RvFunc *f, const IRInstruction *in, const IRInstruction *next);
} RvLowering;

typedef struct {
  int label;
  int used;
} RvRoutine;

#define RV_ATOMIC_COUNT 4

typedef enum {
  RV_SOFT_MUL = 0,
  RV_SOFT_MULHU,
  RV_SOFT_MULH,
  RV_SOFT_MULHSU,
  RV_SOFT_DIVU,
  RV_SOFT_DIV,
  RV_SOFT_MULW,
  RV_SOFT_DIVW,
  RV_SOFT_DIVUW,
  RV_SOFT_COUNT
} RvSoftKind;

typedef struct {
  const IRProgram *prog;
  RiscvEmit *e;
  BinaryEmitter *emitter;
  int xlen;
  int word;
  const RiscvAbi *abi;
  const RvLowering *lower;
  BinaryRelocationKind addr_reloc;
  RvRoutine udiv;
  RvRoutine sdiv;
  RvRoutine atomic[RV_ATOMIC_COUNT];
  RvRoutine soft[RV_SOFT_COUNT];
  RvRoutine copy;
  RvRoutine fill;
  RvRoutine move;
  RvRoutine keep_fill;
  RvRoutine keep_copy;
  RvMap fn_index;
  RvFnInfo *fns;
  size_t fn_count;
  RvMap global_index;
  RvGlobalInfo *globals;
  size_t global_count;
  size_t rodata;
  size_t data;
  size_t bss;
  unsigned string_id;
  int no_homes;
  int debug_frames;
  int mir_baseline;
  int mir_report;
  int mir_check;
  int mir_dry;
  int mir_ranging;
  int mir_choosing;
  void *mir_program;
  const RiscvObjectRequest *object;
  unsigned handler_free;
  size_t functions_end;
  int vector_label;
  int keep_lines;
  int param_align_done;
  int debug_locals;
  RvDebugDef *debug_defs;
  size_t debug_def_count;
  size_t debug_def_cap;
} RvProgram;

int rv_profile_write_map(const RvProgram *p);
int rv_reach_again(RvProgram *p);
void rv_reach_mark(RvProgram *p, void *work, const char *name);
int rv_reach_code(RvProgram *p,
                  int (*scan)(RvProgram *p, size_t index, void *work));

struct RvFunc {
  RvProgram *p;
  RiscvEmit *e;
  const IRFunction *fn;
  RvMap names;
  RvValue *values;
  size_t value_count;
  size_t value_cap;
  RvMap labels;
  int cursor;
  int frame;
  int outgoing;
  int arg_copy;
  int arg_copy_size;
  int sret_slot;
  int *call_buffer;
  const MtlcType *return_type;
  int epilogue;
  int planned;
  unsigned saved;
  int save_area;
  int float_slot;
};

typedef struct {
  const MtlcType *type;
  int size;
  int alignment;
  int aggregate;
} RvArgType;

#define RV_MAX_ARGS 256

typedef struct {
  RvArgType types[RV_MAX_ARGS];
  RiscvArgSpec specs[RV_MAX_ARGS + 1];
  RiscvArgLocation locs[RV_MAX_ARGS + 1];
  int copy_offset[RV_MAX_ARGS];
  int by_address[RV_MAX_ARGS];
  const IROperand *args;
  RvArgType result;
  int lead;
  int sret;
  int count;
  int fixed;
  int stack_bytes;
  int copy_bytes;
  int fresult;
} RvCallPlan;

const char *rv_link_name(const IRModuleSymbol *symbol);
const IRModuleSymbol *rv_module_function(const RvProgram *p,
                                         const char *name);
RvFnInfo *rv_find_fn(const RvProgram *p, const char *name);

#define RV_ASM_CALLEES 8

typedef struct {
  unsigned writes;
  unsigned names;
  int floats;
  int leaves;
  int unknown;
  int opaque;
  int assembly_failed;
  int rets;
  int ra_read;
  int functions;
  int fixed;
  int count;
  int callee_count;
  char callees[RV_ASM_CALLEES][64];
  int64_t sp_delta;
  int ra_slot_count;
  int64_t ra_slots[RV_ASM_CALLEES];
} RvAsmFx;

int rv_asm_effects(const RvProgram *p, const char *text, RvAsmFx *fx);
char *rv_plain_asm_text(const RvProgram *p, const RvFnInfo *info);
int rv_assemble_text(RvProgram *p, RiscvEmit *e, const char *text,
                     const char *where);
void rv_naked_effects(RvProgram *p);
void rv_naked_release(RvProgram *p);
unsigned rv_asm_item_names(const RiscvItem *item);
int rv_handler_free_scan(RvProgram *p);

#define RV_TRAP_VECTOR "mettle_trap_vector"
#define RV_TRAP_VECTORS "mettle_trap_vectors"

int rv_trap_vectored(const RvProgram *p);
const char *rv_trap_cause_handler(int cause);
int rv_emit_trap_vectors(RvProgram *p);
int rv_asm_block_writes(const RvProgram *p, const char *text,
                        unsigned *writes);
int rv_fail(RvFunc *f, const char *fmt, ...);
const char *rv_absent_what(const char *tail);
const char *rv_hosted_module(const IRFunction *fn,
                             const IRModuleSymbol *symbol, const char *name);

int rv_type_is_aggregate(const MtlcType *type);
int rv_type_is_float(const MtlcType *type);
int rv_type_size(const MtlcType *type, int word);
int rv_type_alignment(const MtlcType *type, int word);
int rv_scalar_width(const MtlcType *type, int word, int *is_unsigned);
const MtlcType *rv_lookup_type(const RvProgram *p, const char *name);
int rv_round(int value, int to);

RiscvOp rv_load_op(int size, int is_unsigned);
RiscvOp rv_load_op_w(int size, int is_unsigned, int word);
RiscvOp rv_store_op(int size);
int rv_split(const RvProgram *p);
RiscvOp rv_word_load(const RvFunc *f);
RiscvOp rv_word_store(const RvFunc *f);

RvValue *rv_value(RvFunc *f, const char *name);
int rv_function_layout(RvFunc *f);
int rv_frame_alloc(RvFunc *f, int size, int alignment);
int rv_assign_slots(RvFunc *f);
void rv_value_slot(RvFunc *f, RvValue *v);
void rv_function_free(RvFunc *f);
int rv_slot_address(RvFunc *f, int rd, int offset);
int rv_declare_local(RvFunc *f, const IRInstruction *in);
int rv_label(RvFunc *f, const char *name);

int rv_canonicalize(RvFunc *f, int rd, int rs, int bytes, int is_unsigned);
int rv_canonicalize_type(RvFunc *f, int rd, const MtlcType *type);
int rv_abi_extend(RvFunc *f, int rd, const MtlcType *type);
int rv_load_bytes(RvFunc *f, int rd, int base, int64_t offset, int bytes,
                  int alignment);
int rv_store_bytes(RvFunc *f, int rs, int base, int64_t offset, int bytes,
                   int alignment);
int rv_copy(RvFunc *f, int bytes, int alignment);

RvValue *rv_operand_value(RvFunc *f, const IROperand *op);
int rv_value_is_slot(const RvValue *v);
int rv_symbol_address(RvFunc *f, const RvValue *v, int rd);
int rv_operand_is_aggregate(RvFunc *f, const IROperand *op, int *size);
int rv_assign_takes_chars(RvFunc *f, const IRInstruction *in);
int rv_operand_address(RvFunc *f, const IROperand *op, int rd);
int rv_load_operand(RvFunc *f, const IROperand *op, int rd);
int rv_store_dest(RvFunc *f, const IROperand *op, int rs);

int rv_lower_binary(RvFunc *f, const IRInstruction *in);
int rv_lower_unary(RvFunc *f, const IRInstruction *in);
int rv_lower_cast(RvFunc *f, const IRInstruction *in);
int rv_lower_select(RvFunc *f, const IRInstruction *in);
int rv_compare_value(RvFunc *f, const char *op, int is_unsigned,
                     const IROperand *a, const IROperand *b, int rd);
int rv_try_fuse_branch(RvFunc *f, const IRInstruction *in,
                       const IRInstruction *next);

int rv_access_size(RvFunc *f, const IRInstruction *in);
int rv_access_alignment(RvFunc *f, const IRInstruction *in);
int rv_copy_alignment(RvFunc *f, const IROperand *a, const IROperand *b);
int rv_param_alignments(RvProgram *p);
int rv_assign_wide(RvFunc *f, const IRInstruction *in, int bytes);
int rv_lower_load(RvFunc *f, const IRInstruction *in);
int rv_lower_store(RvFunc *f, const IRInstruction *in);
int rv_lower_address_of(RvFunc *f, const IRInstruction *in);
int rv_lower_assign(RvFunc *f, const IRInstruction *in);
int rv_lower_memcpy(RvFunc *f, const IRInstruction *in);

int rv_call_stack_bytes(RvFunc *f, const IRInstruction *in, int *stack_bytes,
                        int *copy_bytes, int *result_buffer);
int rv_call_plan(RvFunc *f, const IRInstruction *in, RvCallPlan *plan);
int riscv_float_regs_arg(const char *fn, size_t k);
int riscv_float_regs_result(const char *fn);
int riscv_float_regs_used(const char *fn);
int rv_freg_result(const RvProgram *p, const char *fn);
int rv_freg_used(const RvProgram *p, const char *fn);
int rv_freg_indirect(const RvProgram *p);
int rv_freg_wide(const RvProgram *p, const char *fn, const IRInstruction *in);
int rv_pair_to_float(RvFunc *f, int freg, int lo, int hi);
int rv_pair_from_float(RvFunc *f, int freg, int lo, int hi);
const unsigned char *rv_freg_call(const RvProgram *p, const IRInstruction *in,
                                  size_t count, int *result);
int rv_layout_kinds(const RvProgram *p, RiscvArgSpec *specs,
                    const unsigned char *kinds, int count,
                    RiscvArgLocation *locs, int *stack);
int rv_layout_args(const RvProgram *p, const char *fn, RiscvArgSpec *specs,
                   int base, int count, RiscvArgLocation *locs, int *stack);
int rv_indirect_signature_known(RvFunc *f, const IRInstruction *in);
int rv_arg_address(RvFunc *f, const RvCallPlan *plan, int k, int rd);
int rv_arg_copies(RvFunc *f, const RvCallPlan *plan, int base);
int rv_result_pointer(RvFunc *f, const IRInstruction *in,
                      const RvCallPlan *plan, size_t index);
int rv_emit_transfer(RvFunc *f, const IRInstruction *in);
int rv_take_lead_result(RvFunc *f, const IRInstruction *in,
                        const RvCallPlan *plan);
int rv_builtin(RvFunc *f, const IRInstruction *in);
int rv_lower_call(RvFunc *f, const IRInstruction *in, size_t index);
int rv_lower_return(RvFunc *f, const IRInstruction *in);
int rv_home_parameters(RvFunc *f);
int rv_is_builtin_call(const RvProgram *p, const IRInstruction *in);

typedef struct {
  const char *name;
  RiscvOp op;
  int args;
  int rm;
  int float_args;
  int float_result;
  int wide;
} RvHardFloat;

int rv_hard_float_rm(const RvHardFloat *h);
int rv_round_rm(void);

const RvHardFloat *rv_hard_float(const IRInstruction *in);
int rv_hard_float_pair(const RvProgram *p, const IRInstruction *in);
int rv_hard_float_lower(RvFunc *f, const IRInstruction *in);
const RvHardFloat *rv_hard_float_named(const char *name);
int rv_hard_float_pair_emit(RiscvEmit *e, const RvHardFloat *h);
int rv_hard_float_paired(int xlen, const RvHardFloat *h);

int rv_lower_function(RvProgram *p, RvFnInfo *info);
int rv_mir_lower_function(RvProgram *p, RvFnInfo *info);
int rv_mir_prepare(RvProgram *p);
int rv_vector_handlers_check(RvProgram *p);
int rm_vsave_entry(RiscvEmit *e, int xlen);
int rm_vsave_exit(RiscvEmit *e, int xlen, int label);
int riscv_vector_call(const char *name);
int riscv_vector_text(RiscvEmit *e, int xlen, const char *line);
int riscv_lanes_ok(const IRInstruction *in, int xlen);
int riscv_lanes_float(const IRInstruction *in);
int riscv_lanes_args(const IRInstruction *in, IROperand *args);
int riscv_lanes_emit(RiscvEmit *e, int xlen, const IRInstruction *in);
int riscv_vector_call_emit(RiscvEmit *e, int xlen, const char *name);
void rv_mir_release(RvProgram *p);
int rv_lower_inline_asm(RvFunc *f, const IRInstruction *in);
int rv_lower_naked(RvProgram *p, RvFnInfo *info);
int rv_check_interrupt(RvFunc *f);
int rv_interrupt_entry(RvFunc *f);
int rv_interrupt_exit(RvFunc *f);
int rv_mark_asm_names(RvProgram *p, const char *text,
                      void (*mark)(RvProgram *p, void *work, const char *name),
                      void *work);

int rv_emit_globals(RvProgram *p, char *error, size_t error_capacity);
int rv_type_is_cstring(const MtlcType *type);
int rv_string_literal(RvFunc *f, const IROperand *op, int chars_only, int rd);

int rv_pair_load(RvFunc *f, const IROperand *op, int lo, int hi);
int rv_pair_store(RvFunc *f, const IROperand *op, int lo, int hi);
int rv_pair_high(RvFunc *f, int lo, int hi, int is_unsigned);
int rv_pair_canon(RvFunc *f, int lo, int hi, int bytes, int is_unsigned);
int rv_pair_truth(RvFunc *f, int lo, int hi, int rd);
int rv_pair_shift(RvFunc *f, int left, int is_unsigned);
int rv_pair_divide(RvFunc *f, const IRInstruction *in, int is_unsigned);
int rv_pair_lower_binary(RvFunc *f, const IRInstruction *in);
int rv_pair_lower_unary(RvFunc *f, const IRInstruction *in);
int rv_pair_lower_cast(RvFunc *f, const IRInstruction *in);
int rv_pair_lower_select(RvFunc *f, const IRInstruction *in);
int rv_pair_lower_branch(RvFunc *f, const IRInstruction *in);
int rv_pair_try_fuse(RvFunc *f, const IRInstruction *in,
                     const IRInstruction *next);
int rv_pair_lower_load(RvFunc *f, const IRInstruction *in);
int rv_pair_lower_store(RvFunc *f, const IRInstruction *in);
int rv_pair_lower_assign(RvFunc *f, const IRInstruction *in);
int rv_pair_lower_call(RvFunc *f, const IRInstruction *in, size_t index);
int rv_pair_lower_return(RvFunc *f, const IRInstruction *in);
const RvLowering *rv_pair_lowering(void);
const RvLowering *rv_word_lowering_table(void);

#define RV_HOME_REGS 11

typedef struct {
  int start;
  int end;
} RvSpan;

typedef struct {
  int value;
  int no_reg;
  int param;
  unsigned long long weight;
  int first;
  int count;
  int reg;
  int slot;
} RvCand;

typedef struct {
  RvFunc *f;
  int n;
  int *cand_of;
  RvCand *cands;
  int ncand;
  RvSpan *spans;
  int *span_owner;
  int nspans;
  int span_cap;
  int *label_at;
  int *block_of;
  int nblocks;
  int *block_first;
  size_t words;
  unsigned long long *gen;
  unsigned long long *kill;
  unsigned long long *in;
  unsigned long long *out;
} RvLive;

int rv_homes_disabled(void);
int rv_home_reg(int index);
int rv_plan_homes(RvFunc *f);
int rv_live_build(RvLive *L);
void rv_live_free(RvLive *L);
int rv_live_def(const RvLive *L, const IRInstruction *in);
const IROperand *rv_live_use_at(const IRInstruction *in, size_t k);
int rv_live_cand(const RvLive *L, const IROperand *op);
unsigned long long *rv_live_weights(const RvLive *L);
int rv_call_writes_dest(RvFunc *f, const IRInstruction *in);
int rv_save_homes(RvFunc *f, int restore);
RvValue *rv_home_value(RvFunc *f, const IROperand *op);
int rv_move(RvFunc *f, int rd, int rs);
int rv_use(RvFunc *f, const IROperand *op, int scratch, int *reg);
int rv_result_reg(RvFunc *f, const IRInstruction *in, int scratch);
int rv_home_store(RvFunc *f, const RvValue *v, int rs);
int rv_pair_home_load(RvFunc *f, const RvValue *v, int lo, int hi);
int rv_pair_home_store(RvFunc *f, const RvValue *v, int lo, int hi);
int rv_pair_use(RvFunc *f, const IROperand *op, int lo, int hi, int *out);
int rv_pair_result(RvFunc *f, const IRInstruction *in, int lo, int hi,
                   int *out);

const char *rv_hosted_alias(const char *name);
int rv_compact_checks(const IRProgram *prog);
int rv_is_check_routine(const char *name);
int rv_check_jump(RiscvEmit *e, int label);
int rv_check_label(const RvProgram *p, const char *name);
const char *rv_hosted_call_alias(const char *name);
const char *rv_libm_alias(const char *name);
int rv_object_mark(RvProgram *p);
int rv_object_skips(const RvProgram *p, const IRFunction *fn);
void rv_object_roots(RvProgram *p,
                     void (*mark)(RvProgram *p, void *work, const char *name),
                     void *work);
int rv_object_finish(RvProgram *p, size_t text, const char *path, char *error,
                     size_t error_capacity);

int rv_routines_check(const RvProgram *p, char *error, size_t capacity);
int rv_soft(const RvProgram *p);
int rv_soft_level(const RvProgram *p);
int rv_udiv_digits_wanted(const RvProgram *p);
int rv_udiv_digits(RvProgram *p);
int rv_soft_kind(RiscvOp op, int *second);
const char *rv_soft_name(int kind);
RvRoutine *rv_soft_routine(RvProgram *p, const char *name);
int rv_soft_label(RvProgram *p, int kind);
int rv_soft_op(RvProgram *p, RiscvEmit *e, RiscvOp op, int rd, int rs1,
               int rs2);
int rv_emit_soft_routines(RvProgram *p);
int rv_define_soft_routines(RvProgram *p, size_t text, size_t base);
int rv_soft_routines_check(const RvProgram *p, char *error, size_t capacity);
int rv_emit_routines(RvProgram *p);
int rv_emit_atomics(RvProgram *p);
int rv_define_atomics(RvProgram *p, size_t text, size_t base);
RvRoutine *rv_block_routine(RvProgram *p, const char *name);
int rv_keep_area(int word);
int rv_emit_block_routines(RvProgram *p);
int rv_define_block_routines(RvProgram *p, size_t text, size_t base);
int rv_block_routines_check(const RvProgram *p, char *error, size_t capacity);
int rv_define_routines(RvProgram *p, size_t text, size_t base);

#endif
