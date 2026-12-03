#ifndef CODEGEN_BINARY_RISCV_STACK_H
#define CODEGEN_BINARY_RISCV_STACK_H

#include "codegen/binary/riscv_ir_internal.h"
#include "codegen/flat_emitter.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define RS_WHY 224
#define RS_MAX_ARGS 16
#define RS_NO_FN ((size_t)-1)

typedef struct {
  int64_t depth;
  int bounded;
  int returns;
  size_t deep;
  char why[RS_WHY];
  char irq_on[96];
} RsResult;

typedef struct {
  int64_t cycles;
  int bounded;
  char why[RS_WHY];
} RsCycles;

typedef struct {
  const char *name;
  size_t off;
  size_t start;
  size_t end;
  const IRFunction *ir;
  const IRModuleSymbol *sym;
  int addr_taken;
  int interrupt;
  int state;
  RsResult res;
  int cyc_state;
  RsCycles cyc;
  int mask;
} RsFn;

typedef enum {
  RS_ROOT_ENTRY = 0,
  RS_ROOT_MAIN,
  RS_ROOT_IRQ,
  RS_ROOT_HART
} RsRootKind;

typedef struct {
  RsRootKind kind;
  size_t fn;
  size_t item;
  RsResult res;
  RsCycles cyc;
  int thread;
  size_t entry;
  size_t caller;
  int stack_known;
  int64_t stack;
} RsRoot;

typedef struct {
  int count;
  int ret;
  int arg[RS_MAX_ARGS];
} RsKey;

typedef struct {
  RvProgram *p;
  const RiscvEmit *e;
  size_t text;
  RsFn *fns;
  size_t fn_count;
  size_t *by_name;
  size_t name_count;
  const char **names;
  size_t *path;
  unsigned char *path_flat;
  size_t path_count;
  int entering_flat;
  int nest;
  RsRoot *roots;
  size_t root_count;
  size_t root_cap;
  unsigned *seen;
  unsigned stamp;
  int failed;
  size_t thread_main;
  size_t thread_entry;
} RsCtx;

typedef enum {
  RS_FALL = 0,
  RS_BRANCH,
  RS_GOTO,
  RS_CALL,
  RS_TAIL,
  RS_ICALL,
  RS_IJUMP,
  RS_RET,
  RS_STOP
} RsFlow;

typedef struct {
  RsFlow flow;
  size_t target;
} RsStep;

int rs_build(RsCtx *c, size_t base);
size_t rs_fn_of_item(const RsCtx *c, size_t item);
size_t rs_fn_by_name(const RsCtx *c, const char *name);
size_t rs_label_item(const RsCtx *c, int label);
RsStep rs_step(const RsCtx *c, size_t fn, size_t item);
int rs_jump_table(const RsCtx *c, size_t fn, size_t item, size_t *first,
                  size_t *count);
const char *rs_name(const char *name);
void rs_where(const RsCtx *c, size_t item, char *out, size_t size);

int rs_site_targets(RsCtx *c, const IRFunction *fn, const IRInstruction *in,
                    unsigned char *set);
void rs_candidates(RsCtx *c, size_t fn, int jump, size_t **out,
                   size_t *count);
int rs_open_sites(RsCtx *c, size_t fn);

const RsResult *rs_fn_result(RsCtx *c, size_t fn);
void rs_entry_result(RsCtx *c, size_t fn, size_t item, RsResult *out);
void rs_add_root(RsCtx *c, RsRootKind kind, size_t fn, size_t item);
int rs_push_root(RsCtx *c, RsRootKind kind, size_t fn, size_t item);
void rs_seed_threads(RsCtx *c);
void rs_thread_result(RsCtx *c, RsRoot *r);
int rs_thread_clone(const RsCtx *c, size_t fn);

const RsCycles *rs_fn_cycles(RsCtx *c, size_t fn);
void rs_entry_cycles(RsCtx *c, size_t fn, size_t item, RsCycles *out);
void rs_windows(RsCtx *c, FILE *out, int64_t *worst);

int riscv_stack_analyze(RvProgram *p, size_t text, size_t base,
                        FlatLayout *layout, char *error,
                        size_t error_capacity);

#endif
