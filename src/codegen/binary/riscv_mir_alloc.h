#ifndef CODEGEN_BINARY_RISCV_MIR_ALLOC_H
#define CODEGEN_BINARY_RISCV_MIR_ALLOC_H

#include "codegen/binary/riscv_mir.h"

#define RM_MAX_NODES 32000

enum {
  RM_N_PRECOLORED = 0,
  RM_N_INITIAL,
  RM_N_SIMPLIFY,
  RM_N_FREEZE,
  RM_N_SPILL,
  RM_N_SPILLED,
  RM_N_COALESCED,
  RM_N_COLORED,
  RM_N_SELECT
};

enum {
  RM_M_WORKLIST = 0,
  RM_M_ACTIVE,
  RM_M_COALESCED,
  RM_M_CONSTRAINED,
  RM_M_FROZEN
};

typedef struct {
  int *items;
  int len;
  int cap;
} RmList;

typedef struct {
  int dst;
  int src;
  uint64_t weight;
  int state;
} RmMove;

typedef struct {
  RmFunc *m;
  const RmStrategy *st;
  int n;
  size_t row;
  uint64_t *matrix;
  RmList *adj;
  RmList *moves_of;
  int *degree;
  int *state;
  int *alias;
  int *color;
  uint64_t *cost;
  uint32_t *avoid;
  int *gain;
  int *tie;
  RmMove *moves;
  int nmoves;
  int moves_cap;
  RmList simplify;
  RmList freeze;
  RmList worklist_moves;
  RmList select;
  int spill_floor;
  int spilled;
  uint32_t used_callee;
  int64_t coalesce_work;
} RmAlloc;

int rm_list_push(RmList *l, int v);
void rm_list_free(RmList *l);
int rm_interferes(const RmAlloc *a, int u, int v);
int rm_add_edge(RmAlloc *a, int u, int v);
int rm_add_move(RmAlloc *a, int dst, int src, uint64_t weight);
int rm_build_graph(RmAlloc *a);
void rm_color_graph(RmAlloc *a);
int rm_spill_rewrite(RmAlloc *a);
void rm_compress_gain(RmAlloc *a, const RmInst *in);
void rm_recolor_short(RmAlloc *a);

#endif
