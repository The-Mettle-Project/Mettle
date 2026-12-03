#ifndef CODEGEN_BINARY_RISCV_MIR_OPT_H
#define CODEGEN_BINARY_RISCV_MIR_OPT_H

#include "codegen/binary/riscv_mir.h"
#include "codegen/binary/riscv_mir_bits.h"
#include "codegen/binary/riscv_mir_objective.h"

typedef struct {
  RmFunc *m;
  int *defs;
  int *def_at;
  int *uses;
} RmDefs;

int rm_defs_build(RmFunc *m, RmDefs *d);
void rm_defs_free(RmDefs *d);
const RmInst *rm_single_def(const RmDefs *d, int reg);
int rm_label_after(const RmFunc *m, int i, int label);
RiscvOp rm_invert(RiscvOp op);
void rm_fill(RmInst *in, RmKind kind, RiscvOp op, int rd, int rs1, int rs2,
             int64_t imm, int obj);
int rm_fold_extensions(RmFunc *m, RmDefs *d);
int rm_trim_extensions(RmFunc *m, RmDefs *d);
int rm_simplify_jumps(RmFunc *m);
int rm_rotate_loops(RmFunc *m);
int rm_count_form(RmFunc *m);
void rm_set_graph_form(int on);
int rm_graph_form(void);
typedef struct {
  int lo;
  int hi;
  int obj;
  int op;
  int words;
  int64_t offset;
  int64_t freq;
} RmFillSite;

int rm_fill_sites(RmFunc *m, RmFillSite *sites, int max);
int rm_zero_runs(RmFunc *m);
int rm_duplicate_tails(RmFunc *m);

typedef struct {
  RmBlocks b;
  int *pred_start;
  int *pred_list;
  int *idom;
  int *dom_in;
  int *dom_out;
  int *order;
  int *number;
  int reachable;
  int nloops;
  int *loop_head;
  int *loop_parent;
  int *loop_pre;
  int *loop_size;
  int *loop_order;
  uint64_t *loop_blocks;
  size_t words;
  int *block_loop;
} RmCfg;

int rm_cfg_build(const RmFunc *m, RmCfg *g);
void rm_cfg_free(RmCfg *g);
int rm_cfg_dominates(const RmCfg *g, int a, int b);
int rm_cfg_in_loop(const RmCfg *g, int loop, int block);
int rm_cfg_pred_count(const RmCfg *g, int block);
int rm_cfg_insert_point(const RmFunc *m, const RmCfg *g, int block);
int rm_cfg_loop_depth(const RmCfg *g, int block);
int rm_cfg_loop_by_rank(const RmCfg *g, int rank);
int rm_cfg_next_block(const RmCfg *g, int loop, int after);
int rm_count_defs(const RmFunc *m, int *defs);
int rm_pure_value(const RmInst *in);

enum {
  RM_WORK_BASE = 400000,
  RM_WORK_PER_INSTRUCTION = 1500,
  RM_WORK_TRIAL = 60,
  RM_WORK_LOOP_SCAN = 6,
  RM_WORK_CLEANUP_ROUND = 8,
  RM_WORK_OBJECT_WALK = 4,
  RM_RANGE_WORK_BASE = 200000,
  RM_RANGE_WORK_PER_INSTRUCTION = 96,
  RM_RANGE_INSTRUCTIONS = 4000000
};

int rm_cleanup(RmFunc *m);
int rm_cleanup_light(RmFunc *m);
int rm_improve(RmFunc *m);
int rm_pass_skipped(const char *name);
int rm_trial_forced(const char *name);
int rm_profile_taken(const RmInst *br, int64_t *taken, int64_t *fell);
int rm_profile_measured(const RmInst *br, int64_t *taken, int64_t *fell);
int rm_counts_hold(int held);
int rm_counts_wanted(void);
void rm_profile_retest(RmInst *br, RiscvOp op);
void rm_profile_role(RmInst *br, int role);
int rm_profile_active(void);
void rm_profile_pause(int paused);
void rm_profile_ignore(int ignored);
int rm_profile_same_key(const RmInst *a, const RmInst *b);
int rm_profile_blurred(const RmFunc *m);
int rm_profile_edge(const RmCfg *g, const RmInst *br, int to, int64_t freq,
                    int64_t *share);
int rm_profile_trips(const RmFunc *m, const RmCfg *g, int head, int *trips);
int rm_profile_cycle(const RmFunc *m, const RmCfg *g, int loop, int64_t *stay,
                     int64_t *leave);
void rm_pass_changed(const char *name);
int rm_propagate_copies(RmFunc *m);
int rm_forward_copies(RmFunc *m);
int rm_drop_unused(RmFunc *m);
int rm_number_values(RmFunc *m);
int rm_reuse_extended(RmFunc *m);
int rm_estimated_bytes(const RmFunc *m);
int rm_hoist_invariants(RmFunc *m);
int rm_divide_by_constants(RmFunc *m);
int rm_reuse_quotients(RmFunc *m);
int rm_reuse_divisions(RmFunc *m);
int rm_drop_dead_zeroing(RmFunc *m);
int rm_widen_fills(RmFunc *m);
int rm_reduce_strength(RmFunc *m);
int rm_known_bits(RmFunc *m, const RmDefs *d, unsigned char *zeros,
                  unsigned char *signs);
int rm_drop_unreachable(RmFunc *m);
int rm_promote_objects(RmFunc *m);
int rm_convert_branches(RmFunc *m);
int rm_fold_flag_branches(RmFunc *m);
int rm_unroll_loops(RmFunc *m);
int rm_crc_tables(RmFunc *m);
int rm_crc_table_bytes(const char *name, unsigned char *out, size_t size,
                       size_t *used, int *align);
int rm_loop_trips(const RmFunc *m, const RmCfg *g, int head);
typedef struct RmTripMemo {
  const RmFunc *m;
  const RmCfg *g;
  int *trips;
  int *def;
  int ndef;
  struct RmTripMemo *outer;
} RmTripMemo;
void rm_trips_begin(RmTripMemo *t, const RmFunc *m, const RmCfg *g);
void rm_trips_end(RmTripMemo *t);
int rm_loop_counted(const RmFunc *m, const RmCfg *g, int head);
int rm_merge_all_steps(RmFunc *m);
int rm_exact_mode(void);
int rm_loop_exit_share(const RmFunc *m, const RmCfg *g, int from, int to);
void rm_block_frequencies(const RmFunc *m, const RmCfg *g, int64_t *freq);
int64_t rm_edge_frequency(const RmFunc *m, const RmCfg *g,
                          const int64_t *freq, int from, int to);
int rm_loop_entry(const RmFunc *m, int latch, int *entry, int *test,
                  int *trips);
int64_t rm_exact_weight(const RmFunc *m);
int64_t rm_flagged_weight(const RmFunc *m, unsigned int flag);
int rm_split_hint(const RmFunc *m, int at, int taken, int64_t freq,
                  int64_t *share);
void rm_loop_census(const RmFunc *m, int *known, int *unknown);
long rm_trade_cost(int count, int64_t weight);
int rm_place_blocks(RmFunc *m);
int rm_place_chains(RmFunc *m);

typedef struct RmFacts RmFacts;

RmFacts *rm_facts_build(const RmFunc *m);
void rm_facts_free(RmFacts *f);
int rm_fact_decide(const RmFacts *f, int i, int via);
typedef struct {
  const RmFunc *m;
  const RmCfg *g;
  const RmKb *global;
} RmKbCtx;
RmKb rm_kb_inst(const RmFunc *m, const RmInst *in, RmKb a, RmKb b);
RmKb *rm_kb_global(const RmFunc *m);
RmKb rm_kb_at(const RmKbCtx *c, int reg, int i, int via);
RmKb rm_kb_result(const RmKbCtx *c, int i);
int rm_fold_known_bits(RmFunc *m);
int rm_thread_branches(RmFunc *m);
int rm_thread_states(RmFunc *m);
int rm_finish_passes(RmFunc *m);
int rm_pool_constants(RmFunc *m);
int rm_settle(RmFunc *m);
int rm_multiply_by_constants(RmFunc *m);
void rm_exact_frequencies(const RmFunc *m, const RmCfg *g, int64_t *freq);
int rm_fold_local_constants(RmFunc *m);
int rm_fuse_ranges(RmFunc *m);
int rm_reassociate_addresses(RmFunc *m);
int rm_group_invariant_sums(RmFunc *m);
int rm_promote_memory(RmFunc *m);
int rm_hoist_loads(RmFunc *m);
int rm_drop_offset_branches(RmFunc *m);
int rm_hoist_reads(RmFunc *m);
int rm_sink_shifts(RmFunc *m);
int rm_merge_constants(RmFunc *m);
int rm_fold_low_bits(RmFunc *m);

int rm_why_on(void);
int rm_why_line(const RmFunc *m, int at);
void rm_why_trade(const char *what, int line, const RmFunc *before,
                  const RmFunc *after, int taken, long margin);
void rm_why_did(const char *what, int line, long long amount);
void rm_why_declined(const char *what, int line, long long amount);

#endif
