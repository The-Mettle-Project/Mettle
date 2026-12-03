#ifndef CODEGEN_BINARY_RISCV_MIR_PROG_H
#define CODEGEN_BINARY_RISCV_MIR_PROG_H

#include "codegen/binary/riscv_mir.h"

enum { RM_PREP_NONE = 0, RM_PREP_READY, RM_PREP_DECLINED, RM_PREP_ALIAS };

typedef struct {
  int at;
  int length;
  int fragment;
} RmSite;

typedef struct {
  int state;
  RmFunc m;
  RmFrame fr;
  size_t alias;
  RmSite *sites;
  int site_count;
  int site_cap;
  const char *form;
  int winner;
} RmPrepared;

typedef struct {
  RmInst *code;
  int count;
  size_t fn;
  int label;
} RmFragment;

#define RM_ROOT_SET 16

typedef struct {
  int known;
  int count;
  int ids[RM_ROOT_SET];
} RmRootSet;

typedef struct RmRootFacts RmRootFacts;

typedef struct {
  RmPrepared *fns;
  size_t count;
  unsigned char *internal;
  uint64_t *param_dead;
  unsigned char *param_const_known;
  int64_t *param_const;
  unsigned char *result_dead;
  RmRange *range_param;
  int *range_start;
  RmRange *range_result;
  int *range_sites;
  int *range_seen;
  uint64_t *param_single;
  int routine_count;
  int routine_area;
  int save_label[13];
  int restore_label[13];
  RmFragment *fragments;
  int fragment_count;
  int fragment_cap;
  RmRootFacts *roots;
  int *plain_winner;
} RmProgram;

RmProgram *rm_program(const RvProgram *p);
int rm_prune_unreached(RvProgram *p, RmProgram *prog);
void rm_handlers_last(const RvProgram *p, size_t *order, size_t n);
void rm_handler_free_plan(RvProgram *p, RmProgram *prog);
int rm_rename_emitted(RiscvEmit *e, size_t from, int64_t packed);
int rm_conventions_plan(RvProgram *p, RmProgram *prog);
void rm_conventions_free(RmProgram *prog);
void rm_ranges_program(RvProgram *p, RmProgram *prog, const size_t *order,
                       size_t n);
void rm_ranges_program_free(RmProgram *prog);
void rm_roots_program(RvProgram *p, RmProgram *prog);
void rm_roots_free(RmProgram *prog);
int rm_saves_decide(RvProgram *p, RmProgram *prog);
int rm_routine_predict(RvProgram *p, RvFnInfo *info, const RmFunc *m,
                       const RmFrame *fr, int bytes, int64_t weight);
int64_t rm_routine_weight(const RmFrame *fr, uint32_t written);
int rm_saves_emit(RvProgram *p, RmProgram *prog);
int rm_frame_push(RmFunc *m, RmFrame *fr, int word, int k);
void rm_frame_redo(RmFunc *m, RmFrame *fr, int word);
int rm_fold_identical(RvProgram *p, RmProgram *prog);
int rm_anchor_globals(RvProgram *p, RmFunc *m);
int rm_split_absolute(RmFunc *m);
int rm_simplify(RmFunc *m);
int rm_site_add(RmPrepared *slot, int at, int length, int fragment);
int rm_outline(RvProgram *p, RmProgram *prog);
int rm_outline_emit(RvProgram *p, RmProgram *prog);
void rm_outline_free(RmProgram *prog);
const RmSite *rm_site_at(const RvProgram *p, const RvFnInfo *info, int at);
int rm_outline_label(const RvProgram *p, int fragment);
int rm_outline_tail(const RvProgram *p, int fragment);
int rm_emit_fragment(RvProgram *p, RvFnInfo *info, const RmInst *code,
                     int count);
int rm_emit_fragment_bytes(RvProgram *p, RvFnInfo *info, const RmInst *in);
int rm_fold_bind(RvProgram *p, RmProgram *prog, size_t canonical);
void rm_alternatives_link(RvProgram *p, RmProgram *prog);
void rm_alternatives_merge(RvProgram *p, RmProgram *prog, RvFnInfo *info);
int rm_alternatives_choose(RvProgram *p, RmProgram *prog,
                           const size_t *plain);
size_t *rm_alternatives_decide(RvProgram *p, RmProgram *prog);

void rm_param_constants_copy(RmProgram *prog, size_t to, size_t from);
int rm_ir_arg_constant(const IRFunction *fn, size_t at, const IROperand *arg,
                       int64_t *value);

#endif
