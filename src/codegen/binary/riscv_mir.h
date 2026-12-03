#ifndef CODEGEN_BINARY_RISCV_MIR_H
#define CODEGEN_BINARY_RISCV_MIR_H

#include "codegen/binary/riscv_ir_internal.h"

#include <stddef.h>
#include <stdint.h>

#define RM_VREG0 64
#define RM_NONE (-1)
#define RM_MAX_VREGS 24000
#define RM_MAX_SELECT (1 << 20)
#define RM_MAX_CODE (1 << 21)
#define RM_POOL 25
#define RM_LOOP_CAP 6

typedef enum {
  RM_OP = 0,
  RM_LI,
  RM_MV,
  RM_EXT,
  RM_SYM,
  RM_FUNC,
  RM_STR,
  RM_FRAME,
  RM_LOAD_SYM,
  RM_STORE_SYM,
  RM_CALL,
  RM_RET,
  RM_LABEL,
  RM_JUMP,
  RM_BRANCH,
  RM_ENTRY,
  RM_TABLE
} RmKind;

enum {
  RM_F_VOLATILE = 1,
  RM_F_SPILL = 2,
  RM_F_RELOAD = 4,
  RM_F_UNSIGNED = 8,
  RM_F_CHARS = 16,
  RM_F_DEAD = 32,
  RM_F_ROUTINE = 64,
  RM_F_TAIL = 128,
  RM_F_COPIED_TEST = 256,
  RM_F_UNLIKELY = 512,
  RM_F_POOL = 1024,
  RM_F_ARRIVES = 2048,
  RM_F_TABLE = 4096,
  RM_F_ALIGNED = 8192,
  RM_F_ASM = 16384,
  RM_F_ASM_BLOCK = 32768,
  RM_F_FILL = 65536,
  RM_F_INX = 131072
};

typedef struct {
  int64_t lo;
  int64_t hi;
} RmRange;

typedef enum {
  RM_UPPER_UNSEEN = 0,
  RM_UPPER_ZERO_SIGN,
  RM_UPPER_ZERO,
  RM_UPPER_SIGN,
  RM_UPPER_ANY
} RmUpper;

typedef struct {
  unsigned char kind;
  unsigned char op;
  unsigned int flags;
  unsigned char width;
  unsigned char key_op;
  unsigned short key;
  int rd;
  int rs1;
  int rs2;
  int obj;
  int64_t imm;
  const char *sym;
  const IROperand *str;
  uint32_t use_mask;
  uint32_t def_mask;
  uint32_t fmask;
  const SourceLocation *src;
  int dbg;
  unsigned site;
} RmInst;

typedef enum {
  RM_OBJ_LOCAL = 0,
  RM_OBJ_SPILL,
  RM_OBJ_INCOMING
} RmObjKind;

typedef struct {
  int size;
  int align;
  int offset;
  RmObjKind kind;
} RmObj;

#define RM_ARG_FACTS 8
#define RM_ARG_SYMS 4
#define RM_SHARES 16

typedef struct {
  int vreg[RM_ARG_FACTS];
  int64_t fixed[RM_ARG_FACTS];
  unsigned char phys[RM_ARG_FACTS];
  unsigned char known;
  unsigned char used;
  unsigned char apart[RM_ARG_FACTS];
  unsigned char apart_frame;
  unsigned char apart_symbols;
  unsigned char named;
  unsigned char nsyms[RM_ARG_FACTS];
  const char *syms[RM_ARG_FACTS][RM_ARG_SYMS];
} RmArgAlias;

typedef struct {
  RmInst *code;
  int count;
  int cap;
  int nvreg;
  int *origin;
  int origin_cap;
  RmObj *objs;
  int nobj;
  int obj_cap;
  int nlabel;
  int outgoing;
  int *color;
  int failed;
  int xlen;
  int thrifty;
  int once;
  int loops;
  int exhausted;
  int handler;
  uint32_t handler_extra;
  uint32_t handler_fcalls;
  uint32_t handler_free;
  int64_t work;
  int64_t work_limit;
  RmArgAlias args;
  int share_label[RM_SHARES];
  int share_whole[RM_SHARES];
  int nshare;
  int fields;
} RmFunc;

typedef struct {
  int count;
  int *first;
  int *last;
  int *block_of;
  int *label_block;
  int (*succ)[2];
  int *depth;
} RmBlocks;

typedef struct {
  int nodes;
  size_t words;
  uint64_t *in;
  uint64_t *out;
} RmLive;

int rm_init(RmFunc *m);
void rm_free(RmFunc *m);
RmInst *rm_push(RmFunc *m, RmKind kind);
int rm_insert(RmFunc *m, int at, const RmInst *in);
int rm_vreg(RmFunc *m);
int rm_vreg_like(RmFunc *m, int origin);
int rm_origin(const RmFunc *m, int reg);
int rm_object(RmFunc *m, int size, int align, RmObjKind kind);
int rm_label(RmFunc *m);
int rm_is_vreg(int reg);
int rm_in_pool(int reg);
int rm_node(int reg);
int rm_node_reg(int node);
int rm_node_count(const RmFunc *m);
int rm_uses(const RmInst *in, int *out);
int rm_defs(const RmInst *in, int *out);
int rm_has_effect(const RmInst *in);
int rm_ends_block(const RmInst *in);

enum { RM_KEEP_NONE = 0, RM_KEEP_BEGIN, RM_KEEP_ARG, RM_KEEP_CALL };

int rm_keep_part(const RmInst *in);
uint32_t rm_caller_saved_mask(void);
uint32_t rm_pool_mask(void);
void rm_set_e(int on);
void rm_set_source(const SourceLocation *src);
void rm_set_site(unsigned site);
void rm_set_soft(int level);
int rm_soft(void);
int rm_soft_mul(void);
int rm_soft_calls(RmFunc *m);
int rm_e(void);
int rm_pool_size(void);
void rm_compact(RmFunc *m);
int rm_renumber(RmFunc *m);
void rm_dump(const RmFunc *m, const char *title, const char *name);
void rm_roots_note(const RvProgram *p, const IRFunction *fn, RmArgAlias *a);

int rm_blocks_build(const RmFunc *m, RmBlocks *b);
void rm_blocks_free(RmBlocks *b);
int rm_live_build(const RmFunc *m, const RmBlocks *b, RmLive *L);
void rm_live_free(RmLive *L);
int rm_bit(const uint64_t *set, int i);
void rm_bit_set(uint64_t *set, int i);
void rm_bit_clear(uint64_t *set, int i);
void rm_live_step(const RmInst *in, uint64_t *live);

typedef enum { RM_COST_BYTES = 0 } RmCostKind;

typedef enum {
  RM_ORDER_ARGS_FIRST = 0,
  RM_ORDER_TEMPS_FIRST,
  RM_ORDER_ARGS_EAGER,
  RM_ORDER_THRIFTY,
  RM_ORDER_THRIFTY_TEMPS,
  RM_ORDER_THRIFTY_EAGER,
  RM_ORDER_GRAPH,
  RM_ORDER_GRAPH_TEMPS,
  RM_ORDER_GRAPH_EAGER,
  RM_ORDER_COUNT
} RmColorOrder;

typedef struct {
  RmColorOrder order;
  int compressed_bias;
  RmCostKind cost;
  int thrifty;
  int prepared;
  int graph;
  RiscvExtSet ext;
} RmStrategy;

typedef struct {
  int bytes;
  uint32_t writes;
  int stack;
  int leaf;
  int64_t weight;
} RmSummary;

int64_t rm_dynamic_weight(const RmFunc *m);
long rm_objective_cost(int bytes, int64_t weight);
void rm_profile_begin(const RvProgram *p, RvFnInfo *info, RmFunc *base);
void rm_profile_end(void);
int rm_profile_note_flow(RvProgram *p, const RvFnInfo *info, const RmInst *in,
                         size_t item);
void rm_exact_trips(int on);
void rm_classic_estimate(int on);
int64_t rm_reentry_weight(const RmFunc *m, const char *name, uint32_t saved);
int rm_emit_constant(RvProgram *p, RiscvEmit *e, int scratch, int rd,
                     const RmInst *in);
const RmFunc *rm_prepare(const RmFunc *base, RmStrategy *st, RmFunc *prepared,
                        int *ready);
int rm_work(RmFunc *m, int64_t units);
int rm_graph_early(RmFunc *m);
int rm_graph_late(RmFunc *m);
int rm_graph_same(const RmFunc *a, const RmFunc *b);
int rm_graph_forced(void);
void rm_time_allocation(int finished);
int rm_build_tables(RmFunc *m);
int rm_place_arms(RmFunc *m);
int rm_hold_constants(RmFunc *m, int64_t *saved);
int rm_emit_table_branch(RiscvEmit *e, const int *labels, int reg,
                         const RmInst *in);

int rm_copy(RmFunc *to, const RmFunc *from);
int rm_optimize(RmFunc *m, const RmStrategy *st);
int rm_zero_undefined(RmFunc *m);
int rm_adce(RmFunc *m);
RmUpper rm_upper_meet(RmUpper a, RmUpper b);
RmUpper rm_upper_of_constant(int64_t value);
int rm_tidy(RmFunc *m);
int rm_schedule_loads(RmFunc *m);
int rm_sink_copies(RmFunc *m);

int rm_allocate(RmFunc *m, const RmStrategy *st, char *why, size_t why_size);
int rm_check(const RmFunc *m, char *why, size_t why_size);

typedef struct {
  int frame;
  int ra_offset;
  int calls;
  uint32_t saved;
  int save_offset[32];
  int routine;
  int routine_area;
  int push;
  int handler;
  uint32_t fsaved;
  int fsave_offset[32];
} RmFrame;

int rm_frame_layout(RmFunc *m, RmFrame *fr, int word);
int rm_prologue(const RmFrame *fr, int word, RmInst *out);
int rm_epilogue(const RmFrame *fr, int word, RmInst *out);
int rm_saved_prefix(const RmFrame *fr);
int rm_frame_routine(RmFunc *m, RmFrame *fr, int word, int k, int area);
int rm_routine_list(int word, int count, int area, int restore,
                    RmInst *out);
int rm_frame_check(const RmFunc *m, const RmFrame *fr, char *why,
                   size_t why_size);
uint32_t rm_handler_fwritten(const RmFunc *m);
uint32_t rm_handler_call_floats(const RvProgram *p, const RmInst *in);
uint32_t rm_handler_call_ints(const RvProgram *p, const RmInst *in);
int rm_handler_prepare(RvProgram *p, RmFunc *m);
int rm_handler_frame(RvProgram *p, RvFnInfo *info, RmFunc *m, RmFrame *fr);
int rm_handler_check(const RvProgram *p, const RmFunc *m, const RmFrame *fr,
                     char *why, size_t why_size);
void rm_float_reach(RvProgram *p);
void rm_handler_rename(const RvProgram *p, RmFunc *m);
uint32_t rm_handler_written(const RmFunc *m, int *calls);
int rm_emit(RvProgram *p, RvFnInfo *info, const RmFunc *m, const RmFrame *fr,
            RiscvEmit *e, int scratch);

#define RM_NOT_PREPARED (-2)

int rm_program_stash(RvProgram *p, RvFnInfo *info, RmFunc *m,
                     const RmFrame *fr, int winner);
int rm_program_replay(RvProgram *p, RvFnInfo *info);
uint32_t rm_call_clobbers(const RvProgram *p, const char *callee);
int rm_shared_label(const RvProgram *p, int restore, int count);
int rm_mark_tail_calls(RmFunc *m);

typedef struct {
  int prologue_at;
  int bare_ret;
} RmWrap;

int rm_wrap_plan(const RmFunc *m, const RmFrame *fr, RmWrap *w);
int rm_param_dead(const RvProgram *p, const char *callee, int k);
int rm_param_constant(const RvProgram *p, const char *name, int k,
                      int64_t *value);
void rm_force_fixed_args(int on);
int rm_param_single(const RvProgram *p, const char *callee, int k);
void rm_program_note_single(const RvProgram *p, const char *name, int k);
int rm_result_dead(const RvProgram *p, const RvFnInfo *info);

typedef struct RmSel RmSel;

int rm_select(RmSel *s);
RmSel *rm_sel_create(RvProgram *p, RvFnInfo *info, RmFunc *m);
void rm_sel_destroy(RmSel *s);
const char *rm_sel_reason(const RmSel *s);

#endif
