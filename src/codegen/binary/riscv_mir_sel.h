#ifndef CODEGEN_BINARY_RISCV_MIR_SEL_H
#define CODEGEN_BINARY_RISCV_MIR_SEL_H

#include "codegen/binary/riscv_mir.h"

typedef struct {
  int at;
  int k;
  RmRange range;
} RmRangeArg;

typedef struct {
  RmRange *value;
  size_t count;
  RmRange result;
  RmRangeArg *args;
  int arg_count;
  unsigned char *nonneg;
} RmRanges;

struct RmSel {
  RvProgram *p;
  RvProgram probe_program;
  RiscvEmit scratch;
  RvFunc f;
  RmFunc *m;
  RvFnInfo *info;
  int *home;
  int *obj;
  RvMap labels;
  int labels_ready;
  int sret;
  int arg_copy;
  int incoming;
  int *call_obj;
  int declined;
  char reason[192];
  int word;
  int *home_hi;
  unsigned char *upper;
  void *oracle;
  const char *call_name;
  RmRanges *ranges;
  int range_stopped;
  int copy_align;
  int dbg_flow;
  int dbg_prev;
  size_t dbg_values;
};

typedef enum { RM_HI_REG = 0, RM_HI_ZERO, RM_HI_SIGN } RmHiKind;

typedef struct {
  int lo;
  int hi;
  unsigned char kind;
  unsigned char zero_ok;
  unsigned char sign_ok;
  unsigned char is_const;
  int64_t value;
} RmPair;

int rm_decline(RmSel *s, const char *fmt, ...);
int rm_dbg_note(RmSel *s, const IRInstruction *in, int count, int start);
void rm_dbg_begin(RmSel *s);
int rm_ok(RmSel *s);

int rm_e_op(RmSel *s, RiscvOp op, int rd, int rs1, int rs2);
int rm_e_imm(RmSel *s, RiscvOp op, int rd, int rs1, int64_t imm);
int rm_e_li(RmSel *s, int rd, int64_t value);
int rm_e_mv(RmSel *s, int rd, int rs);
int rm_e_arrives(RmSel *s, int rd, int rs, const MtlcType *type);
int rm_e_ext(RmSel *s, int rd, int rs, int bytes, int is_unsigned);
int rm_e_load(RmSel *s, RiscvOp op, int rd, int base, int64_t offset);
int rm_e_store(RmSel *s, RiscvOp op, int value, int base, int64_t offset);
int rm_e_load_obj(RmSel *s, RiscvOp op, int rd, int obj, int64_t offset);
int rm_e_store_obj(RmSel *s, RiscvOp op, int value, int obj, int64_t offset);
int rm_e_frame(RmSel *s, int rd, int obj, int64_t offset);
int rm_e_branch(RmSel *s, RiscvOp op, int a, int b, int label);
int rm_e_jump(RmSel *s, int label);
int rm_e_label(RmSel *s, int label);
int rm_new(RmSel *s);

RvValue *rm_value(RmSel *s, const IROperand *op);
int rm_value_index(RmSel *s, const RvValue *v);
int rm_ir_label(RmSel *s, const char *name);
int rm_use(RmSel *s, const IROperand *op, int *reg);
int rm_use_fresh(RmSel *s, const IROperand *op, int *reg);
int rm_store_dest(RmSel *s, const IROperand *op, int reg);
int rm_symbol_address(RmSel *s, const RvValue *v, int rd);
int rm_operand_address(RmSel *s, const IROperand *op, int *reg);
int rm_string(RmSel *s, const IROperand *op, int chars_only, int rd);
int rm_canon_type(RmSel *s, int rd, int rs, const MtlcType *type);

int rm_load_bytes(RmSel *s, int rd, int base, int64_t offset, int bytes,
                  int alignment);
int rm_store_bytes(RmSel *s, int value, int base, int64_t offset, int bytes,
                   int alignment);
int rm_copy_bytes(RmSel *s, int dst, int src, int bytes, int alignment);

int rm_sel_binary(RmSel *s, const IRInstruction *in);
int rm_sel_unary(RmSel *s, const IRInstruction *in);
int rm_sel_cast(RmSel *s, const IRInstruction *in);
int rm_sel_select(RmSel *s, const IRInstruction *in);
int rm_sel_fuse(RmSel *s, const IRInstruction *in, const IRInstruction *next);
int rm_sel_branch(RmSel *s, const IRInstruction *in);

int rm_loads_literal_chars(RmSel *s, const IRInstruction *in, int size);
int rm_sel_load(RmSel *s, const IRInstruction *in);
int rm_sel_store(RmSel *s, const IRInstruction *in);
int rm_sel_address_of(RmSel *s, const IRInstruction *in);
int rm_sel_assign(RmSel *s, const IRInstruction *in);
int rm_sel_memcpy(RmSel *s, const IRInstruction *in);
int rm_zero_fill(RmSel *s, const IRInstruction *in);

int rm_sel_call(RmSel *s, const IRInstruction *in, size_t index);
int rm_sel_asm(RmSel *s, const IRInstruction *in);
int rm_sel_return(RmSel *s, const IRInstruction *in);
int rm_sel_params(RmSel *s);
int rm_abi_canonical(RmSel *s, const MtlcType *type);
void rm_describe(int word, const MtlcType *type, RvArgType *out);

int rm_upper_plan(RmSel *s);
int rm_upper_report(RmSel *s, const RmFunc *base, char *out, size_t size);
RmUpper rm_upper_of_type(RmSel *s, const MtlcType *type);
RmUpper rm_upper_plain(RmSel *s, const IRInstruction *in);
int rm_upper_dest(RmSel *s, const IRInstruction *in);
void rm_ranges_plan(RmSel *s);
void rm_ranges_free(RmSel *s);
RmUpper rm_ranges_upper(const RmSel *s, int idx);
int rm_division_nonneg(const RmSel *s, const IRInstruction *in);
int rm_check_proven(const RmSel *s, const IRInstruction *in);
int rm_compare_decided(const RmSel *s, const IRInstruction *in);
const IROperand *rm_power_divisor(RmSel *s, const IRInstruction *in);
RmRange rm_program_param(const RvProgram *p, const char *name, int k);
RmRange rm_program_result(const RvProgram *p, const char *name);
RmPair rm_pair_implied(int lo, RmUpper upper);
int rm_pair_hi(RmSel *s, const RmPair *v);
int rm_pair_use(RmSel *s, const IROperand *op, RmPair *out);
int rm_pair_store_dest(RmSel *s, const IROperand *op, const RmPair *v);
int rm_pair_wants_hi(RmSel *s, const IROperand *op);
int rm_pair_value_symbol(RmSel *s, RvValue *v, RmPair *out);
int rm_pair_canon(RmSel *s, int lo, int bytes, int is_unsigned, RmPair *out);
int rm_pair_truth(RmSel *s, const RmPair *v, int *rd);

int rm_pair_sel_binary(RmSel *s, const IRInstruction *in);
int rm_pair_sel_unary(RmSel *s, const IRInstruction *in);
int rm_pair_sel_cast(RmSel *s, const IRInstruction *in);
int rm_pair_sel_select(RmSel *s, const IRInstruction *in);
int rm_pair_sel_fuse(RmSel *s, const IRInstruction *in,
                     const IRInstruction *next);
int rm_pair_sel_branch(RmSel *s, const IRInstruction *in);
int rm_pair_sel_load(RmSel *s, const IRInstruction *in);
int rm_pair_sel_store(RmSel *s, const IRInstruction *in);
int rm_pair_sel_assign(RmSel *s, const IRInstruction *in);
int rm_pair_sel_call(RmSel *s, const IRInstruction *in);
int rm_pair_sel_return(RmSel *s, const IRInstruction *in);
int rm_pair_sel_params(RmSel *s);
int rm_pair_branch_if_false(RmSel *s, const char *op, int is_unsigned,
                            const RmPair *x, const RmPair *y, int label);
int rm_pair_compare(RmSel *s, const char *op, int is_unsigned,
                    const RmPair *x, const RmPair *y, int rd);

int rm_word_compare(RmSel *s, const char *op, int is_unsigned, int a, int b,
                    int rd);
int rm_word_compare_imm(RmSel *s, const char *op, int is_unsigned, int a,
                        int64_t value, int rd);
int rm_word_branch_if_false(RmSel *s, const char *op, int is_unsigned, int x,
                            int y, int label);
int rm_literal_fills(RmSel *s, const IROperand *op, int bytes);
int rm_store_literal(RmSel *s, int dst, const IROperand *literal);
int rm_assign_wide(RmSel *s, const IRInstruction *in, int bytes);
int rm_access_size(RmSel *s, const IRInstruction *in);
int rm_access_alignment(RmSel *s, const IRInstruction *in);
void rm_mark_volatile(RmSel *s, const IRInstruction *in);
void rm_mark_aligned(RmSel *s, const IRInstruction *in);
int rm_named(RmSel *s, RmKind kind, int rd, const char *name, int64_t addend);
int rm_load_word_symbol(RmSel *s, const RvValue *v, RiscvOp op, int rd,
                        int64_t addend);
int rm_store_word_symbol(RmSel *s, const RvValue *v, RiscvOp op, int value,
                         int64_t addend);

int rm_arg_address(RmSel *s, const RvCallPlan *plan, int k, int *reg);
int rm_float_transfer(RmSel *s, int to_float, int bits, int freg, int value);
int rm_float_pair_transfer(RmSel *s, int to_float, int freg, int lo,
                           int hi);
int rm_take_lead(RmSel *s, const IRInstruction *in, const RvCallPlan *plan,
                 int lo, int hi);
int rm_result_regs(RmSel *s, int *lo, int *hi);
int rm_pair_small_divide(RmSel *s, int remainder, int is_unsigned,
                         const RmPair *x, int64_t m, int *lo, int *hi);
int rm_small_divisor(const RmPair *y);
int rm_arg_dead(RmSel *s, const RvCallPlan *plan, int k);
int rm_arg_copies_all(RmSel *s, const RvCallPlan *plan, int base);
int rm_call_target(RmSel *s, const IRInstruction *in, int *target);
int rm_call_buffer(RmSel *s, const IRInstruction *in, int *buffer);
int rm_builtin_call(RmSel *s, const IRInstruction *in);
int rm_hard_float_sel(RmSel *s, const IRInstruction *in);
int rm_emit_call_regs(RmSel *s, const IRInstruction *in, const int *regs,
                      const int *values, int count, int target);
int rm_routine_call(RmSel *s, const char *name, const int *regs,
                    const int *values, int count);
int rm_isa_select(RvProgram *p, RmFunc *m);
int rm_frame_choose(RvProgram *p, RvFnInfo *info, RmFunc *m, RmFrame *fr);

#endif
