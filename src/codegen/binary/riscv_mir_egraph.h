#ifndef CODEGEN_BINARY_RISCV_MIR_EGRAPH_H
#define CODEGEN_BINARY_RISCV_MIR_EGRAPH_H

#include "codegen/binary/riscv_mir_opt.h"

#include <stdio.h>

#define RG_NONE (-1)
#define RG_ALIAS_CLASSES 60
#define RG_MAX_BLOCKS 3000
#define RG_MAX_INSTRUCTIONS 24000
#define RG_MAX_PHIS 60000
#define RG_NODES_PER_INSTRUCTION 12
#define RG_NODES_BASE 2048
#define RG_RULES_PER_INSTRUCTION 24
#define RG_RULES_BASE 4096
#define RG_RULE_DEPTH 6
#define RG_CLASS_SCAN 8
#define RG_WORK_NODE 8
#define RG_WORK_RULE 4
#define RG_CLOSURE_ROUNDS 8
#define RG_PRE_ROUNDS 2
#define RG_PRE_SCAN 32
#define RG_PRE_REGION 16

typedef enum {
  RG_OP = 0,
  RG_LI,
  RG_EXT,
  RG_SYM,
  RG_FUNC,
  RG_FRAME,
  RG_LOAD,
  RG_PHI,
  RG_OPAQUE
} RgKind;

enum { RG_BASE_REG = 0, RG_BASE_SYM, RG_BASE_OBJ };

enum { RG_ATTR_CONST = 1, RG_ATTR_SYM = 2, RG_ATTR_FRAME = 4 };

typedef struct {
  unsigned char kind;
  unsigned char op;
  unsigned char width;
  unsigned char base;
  unsigned char seeded;
  unsigned short flags;
  int a;
  int b;
  int obj;
  int64_t imm;
  const char *sym;
  int ver0;
  int ver1;
  int site;
  int block;
  int next;
  int hash_next;
} RgNode;

typedef struct {
  RmFunc *m;
  int xlen;
  RgNode *node;
  int count;
  int cap;
  int *parent;
  int *head;
  int *tail;
  int *size;
  unsigned char *attr;
  int64_t *value;
  const char **attr_sym;
  int *attr_obj;
  unsigned char *zeros;
  unsigned char *signs;
  int *bucket;
  int buckets;
  int max_nodes;
  int64_t max_rules;
  int64_t applied;
  int depth;
  int block;
  int over;
  int failed;
  int no_rules;
} RgGraph;

typedef struct {
  const RmFunc *m;
  RmCfg g;
  int nblock;
  int *pre;
  int *post;
  int *walk;
  int *child_start;
  int *child_list;
  int nphi;
  int *phi_start;
  int *phi_var;
  int *arg_start;
  int nargs;
} RgSsa;

typedef struct {
  int nclass;
  int ncomp;
  const char *sym[RG_ALIAS_CLASSES];
  int obj[RG_ALIAS_CLASSES];
  unsigned char exposed[RG_ALIAS_CLASSES];
  int *base;
  int *site;
  int *in;
  int *out;
  int nblock;
  int sticky;
} RgMem;

typedef enum {
  RG_SITE_SKELETON = 0,
  RG_SITE_VALUE,
  RG_SITE_LOAD,
  RG_SITE_COPY
} RgSiteKind;

typedef struct {
  int rd;
  int rs1;
  int rs2;
  int node;
  unsigned char kind;
} RgSite;

typedef struct {
  RmFunc *m;
  RgSsa ssa;
  RgMem mem;
  RgGraph graph;
  RgSite *site;
  int *phi_class;
  int *arg_class;
  int *arg_anchor;
  int *cur;
  int *undo_var;
  int *undo_class;
  int undo_count;
  int undo_cap;
  int *vec;
  unsigned char *zeros;
  unsigned char *signs;
  int known;
  int no_forward;
} RgBuild;

typedef struct {
  RmInst *v;
  int n;
  int cap;
} RgList;

typedef struct {
  RgSsa *s;
  RmFunc *m;
  RgList *body;
  RmInst *term;
  unsigned char *has_term;
  int *phi_dst;
  int *arg_reg;
  int64_t *arg_imm;
  unsigned char *arg_const;
} RgOut;

int rg_graph_init(RgGraph *g, RmFunc *m);
void rg_graph_free(RgGraph *g);
int rg_find(const RgGraph *g, int c);
int rg_leaf(RgGraph *g, RgKind kind);
int rg_make(RgGraph *g, const RgNode *key);
int rg_make_node(RgGraph *g, const RgNode *key, int *node);
int rg_lookup(const RgGraph *g, const RgNode *key);
int rg_constant(RgGraph *g, int64_t value);
int rg_is_constant(const RgGraph *g, int c, int64_t *value);
int64_t rg_wrap(const RgGraph *g, int64_t value);
void rg_union(RgGraph *g, int a, int b);
int rg_rebuild(RgGraph *g);
void rg_node_clear(RgNode *n, RgKind kind);
void rg_fact(RgGraph *g, int c, int zeros, int signs);
int rg_commutative(RiscvOp op);

int rg_rules_apply(RgGraph *g, int node);
int rg_rules_count(void);
void rg_rules_dump(FILE *out);
void rg_rules_dump_once(void);

int rg_ssa_build(RgSsa *s, const RmFunc *m);
void rg_ssa_free(RgSsa *s);
int rg_ssa_dominates(const RgSsa *s, int a, int b);
int rg_ssa_pred_count(const RgSsa *s, int block);
int rg_ssa_pred(const RgSsa *s, int block, int slot);
int rg_ssa_slot(const RgSsa *s, int pred, int block);
int rg_ssa_leave(RgOut *o);
int rg_list_push(RgList *l, const RmInst *in);

int rg_mem_build(RgMem *mem, const RmFunc *m, const RmCfg *g);
void rg_mem_free(RgMem *mem);
void rg_mem_step(const RgMem *mem, const RmFunc *m, int at, int *vec);
void rg_mem_key(const RgMem *mem, int site, const int *vec, int *v0, int *v1);
int rg_mem_is_load(const RmInst *in);
int rg_mem_is_store(const RmInst *in);
const char *rg_mem_symbol(const RgMem *mem, const char *sym);

int rg_build(RgBuild *b, RmFunc *m);
int rg_phis(RgBuild *b);
void rg_build_free(RgBuild *b);

int rm_graph(RmFunc *m);

#endif
