#ifndef CODEGEN_BINARY_RISCV_IR_ZERO_H
#define CODEGEN_BINARY_RISCV_IR_ZERO_H

#include "codegen/binary/riscv_ir_internal.h"

#include <stdint.h>

#define RZ_NONE (-1)
#define RZ_VARIABLE (-2)
#define RZ_MAX_TUPLES 64
#define RZ_MAX_LOADS 64

typedef struct {
  int local;
  int64_t offset;
  int index;
  int64_t scale;
  int site;
} RzAddr;

typedef struct {
  const char *name;
  int64_t size;
  int escaped;
} RzLocal;

typedef struct {
  int count;
  int *succ;
  int *succ_start;
  int *pred;
  int *pred_start;
  int *first;
  int *last;
  int *block_of;
  int *idom;
  int *order;
  int reachable;
  int nloops;
  int *loop_head;
  unsigned char *loop_body;
  int64_t *loop_trip;
} RzCfg;

typedef struct {
  IRFunction *fn;
  const IRProgram *prog;
  const char *param;
  int64_t param_size;
  int param_id;
  int word;
  int fills_known;
  RvMap names;
  int nnames;
  const char **name_text;
  int *defs;
  int *def_at;
  unsigned char *is_temp;
  unsigned char *in_memory;
  unsigned char *nonneg;
  RzAddr *addr;
  RzLocal *locals;
  int nlocals;
  RzCfg g;
  struct RzAccess *access;
} RzFunc;

typedef enum {
  RZ_ACCESS_NONE = 0,
  RZ_ACCESS_LOAD,
  RZ_ACCESS_STORE,
  RZ_ACCESS_FILL,
  RZ_ACCESS_COPY
} RzAccessKind;

typedef struct RzAccess {
  RzAccessKind kind;
  RzAddr at;
  RzAddr from;
  int64_t size;
  int zero;
  int value;
} RzAccess;

int rz_name(const RzFunc *z, const IROperand *op);
int rz_cast_width(const RzFunc *z, const IRInstruction *in);
int rz_access(const RzFunc *z, int i, RzAccess *a);
void rz_access_freeze(RzFunc *z);
void rz_access_thaw(RzFunc *z);
int rz_int(const IROperand *op, int64_t *value);
int rz_is_op(const IRInstruction *in, const char *text);
int rz_single_def(const RzFunc *z, int name);
int rz_writes_name(const RzFunc *z, int i, int name);
int rz_const_name(const RzFunc *z, int name, int64_t *value, int depth);

int rz_cfg_build(RzFunc *z);
void rz_cfg_free(RzCfg *g);
int rz_dominates(const RzCfg *g, int a, int b);
int rz_in_loop(const RzCfg *g, int loop, int block);
int rz_guard(const RzFunc *z, int site, int x, int *bound, int *is_unsigned);
int rz_last_real(const IRFunction *fn, int first, int last);
int rz_chain_clean(const RzFunc *z, int site, int top, int name);
void rz_nonneg(RzFunc *z);

int rz_header_test(const RzFunc *z, int loop, int *test_at);
int rz_step_of(const RzFunc *z, int at, int var, int64_t *step);

int rz_prefix_reads(RzFunc *z, int local, unsigned char *covered,
                    int *forward);
int rz_fill_reads(RzFunc *z, int local, unsigned char *covered);

int rz_forward_zero_copies(RzFunc *z, int *changed);
int rz_open(RzFunc *z, IRFunction *fn, int word, int fills_known);
void rz_close(RzFunc *z);
int rz_function_supported(const IRFunction *fn);
IRFunction *rz_callee(const RzFunc *z, const IRInstruction *in);
int rz_call_offset(const RzFunc *z, int i, int local, int64_t *offset);
int rz_param_reads(const RzFunc *z, int i, int local, uint64_t *bits);
int rz_drop_dead_zeroing(RzFunc *z, int *changed);

#endif
