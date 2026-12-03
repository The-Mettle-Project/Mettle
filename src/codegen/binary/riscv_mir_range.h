#ifndef CODEGEN_BINARY_RISCV_MIR_RANGE_H
#define CODEGEN_BINARY_RISCV_MIR_RANGE_H

#include "codegen/binary/riscv_mir_sel.h"

typedef enum {
  RM_RC_NONE = 0,
  RM_RC_ADD,
  RM_RC_SUB,
  RM_RC_MUL,
  RM_RC_AND,
  RM_RC_OR,
  RM_RC_XOR,
  RM_RC_SHL,
  RM_RC_SHR,
  RM_RC_DIV,
  RM_RC_REM,
  RM_RC_LT,
  RM_RC_LE,
  RM_RC_GT,
  RM_RC_GE,
  RM_RC_EQ,
  RM_RC_NE,
  RM_RC_TRUTH,
  RM_RC_NEG,
  RM_RC_NOT,
  RM_RC_CAST,
  RM_RC_COPY,
  RM_RC_SELECT
} RmRangeCode;

enum {
  RM_RANGE_SWEEPS = 48,
  RM_RANGE_PATIENCE = 2,
  RM_RANGE_MARK_STEPS = 4,
  RM_RANGE_MARKS = 64,
  RM_RANGE_GUARDS_PER_VALUE = 16,
  RM_RANGE_NARROWINGS = 3,
  RM_RANGE_SUM_ROUNDS = 2,
  RM_RANGE_TRIPS_MAX = 1 << 30
};

typedef struct {
  int block;
  int pos;
  int value;
  int at;
  unsigned char rel;
  unsigned char is_unsigned;
  unsigned char other;
  unsigned char late;
  unsigned char fixed;
  RmRange bound;
} RmGuard;

typedef struct {
  int guard;
  int next;
} RmGuardLink;

typedef struct {
  int at;
  int k;
  int value;
  RmRange fixed;
} RmExtraUse;

typedef struct {
  RmSel *s;
  const IRFunction *fn;
  int n;
  int nv;
  int nb;
  unsigned char *code;
  int *width;
  RmRange *fixed;
  int *extra_of;
  int *dest;
  int *opv;
  RmRange *opr;
  int *block_of;
  int *first;
  int *succ;
  int *pred_start;
  int *pred;
  int *idom;
  int *pre;
  int *post;
  int *rpo;
  int reach;
  int *def_start;
  int *def_at;
  int *use_start;
  int *use_at;
  int *use_first;
  RmGuardLink *links;
  int link_count;
  int link_cap;
  RmGuard *guards;
  int guard_count;
  int guard_cap;
  unsigned char *guards_of;
  unsigned char *taint;
  int *stack;
  RmExtraUse *extra;
  int nx;
  RmRange *x;
  RmRange *y;
  RmRange *seed;
  RmRange *fit;
  unsigned char *grow;
  int64_t marks[RM_RANGE_MARKS];
  int mark_count;
  int64_t work;
  int64_t work_limit;
  int nloops;
  int *loop_head;
  int *loop_parent;
  int *block_loop;
  int64_t *loop_trips;
  int *loop_counter;
  int reducible;
  int floats;
} RmRangeCtx;

RmRange rm_range_full(void);
RmRange rm_range_none(void);
RmRange rm_range_point(int64_t v);
RmRange rm_range_make(int64_t lo, int64_t hi);
int rm_range_empty(RmRange r);
int rm_range_is_full(RmRange r);
int rm_range_same(RmRange a, RmRange b);
RmRange rm_range_join(RmRange a, RmRange b);
RmRange rm_range_meet(RmRange a, RmRange b);
int rm_range_within(RmRange a, RmRange b);
RmRange rm_range_width(int width, int is_unsigned);
RmRange rm_range_fit(RmRange r, RmRange type);
int rm_range_add_ok(int64_t a, int64_t b, int64_t *out);
int rm_range_mul_ok(int64_t a, int64_t b, int64_t *out);
RmRange rm_range_add(RmRange a, RmRange b);
RmRange rm_range_sub(RmRange a, RmRange b);
RmRange rm_range_mul(RmRange a, RmRange b);
RmRange rm_range_negate(RmRange a);
RmRange rm_range_invert(RmRange a);
RmRange rm_range_and(RmRange a, RmRange b);
RmRange rm_range_or(RmRange a, RmRange b);
RmRange rm_range_xor(RmRange a, RmRange b);
RmRange rm_range_shift_left(RmRange a, RmRange b, int bits);
RmRange rm_range_shift_right(RmRange a, RmRange b, int bits, int is_unsigned);
RmRange rm_range_divide(RmRange a, RmRange b, int is_unsigned);
RmRange rm_range_remainder(RmRange a, RmRange b, int is_unsigned);
RmRange rm_range_guard(int rel, int is_unsigned, RmRange cur, RmRange other);

int rm_range_cfg(RmRangeCtx *c);
int rm_range_dominates(const RmRangeCtx *c, int a, int b);
int rm_range_guards(RmRangeCtx *c);
RmRange rm_range_use(RmRangeCtx *c, int use, int depth);
uint64_t rm_range_floor(RmRangeCtx *c, int use);
RmRange rm_range_def(RmRangeCtx *c, int i);
RmRange rm_range_type(RmSel *s, const MtlcType *type);
int rm_range_loops(RmRangeCtx *c);
int rm_range_sums(RmRangeCtx *c);
int rm_range_spend(RmRangeCtx *c, int64_t units);

#endif
