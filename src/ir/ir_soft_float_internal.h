#ifndef IR_SOFT_FLOAT_INTERNAL_H
#define IR_SOFT_FLOAT_INTERNAL_H

#include "ir_soft_float.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
  const char **keys;
  int *bits;
  const MtlcType **types;
  size_t capacity;
  size_t count;
} SfNames;

typedef struct {
  IRProgram *program;
  unsigned widths;
  const MtlcType *i32;
  const MtlcType *i64;
  const MtlcType *u16;
  int report;
} SfPass;

typedef struct {
  SfPass *pass;
  IRFunction *fn;
  SfNames names;
  const IRInstruction *old;
  size_t old_count;
  unsigned next_temp;
  int failed;
  char reason[200];
} SfFunc;

int sf_type_bits(const MtlcType *type);
const MtlcType *sf_carrier_type(const SfPass *pass, int bits);
const char *sf_carrier_name(int bits);
const MtlcType *sf_soften_type(const SfPass *pass, const MtlcType *type);
long long sf_const_bits(double value, int bits);
int sf_fail(SfFunc *f, const char *fmt, ...);

int sf_names_find(const SfNames *names, const char *key);
int sf_names_put(SfNames *names, const char *key, int bits,
                 const MtlcType *type);
void sf_names_free(SfNames *names);

const IRModuleSymbol *sf_function_symbol(const SfFunc *f, const char *name);
const MtlcType *sf_named_type(const SfFunc *f, const char *name);
const MtlcType *sf_value_type(const SfFunc *f, const IROperand *op);
int sf_operand_bits(const SfFunc *f, const IROperand *op);
int sf_half_global(const SfFunc *f, const IROperand *op);
const MtlcType *sf_indirect_type(const SfFunc *f, const IRInstruction *in);
int sf_result_bits(const SfFunc *f, const IRInstruction *in);

int sf_function_needs_floats(SfPass *pass, IRFunction *fn, int *needs);

int sf_emit(SfFunc *f, const IRInstruction *in);
int sf_rewrite(SfFunc *f, const IRInstruction *in);

#endif
