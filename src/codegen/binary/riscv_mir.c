#include "codegen/binary/riscv_mir.h"
#include "common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RM_POOL_MASK 0x3FFFFFE0u
#define RM_CALLER_MASK 0x3003FCE0u
#define RM_E_POOL_MASK 0x0000FFE0u
#define RM_E_CALLER_MASK 0x0000FCE0u
#define RM_E_POOL 11

static MTLC_THREAD_LOCAL int g_rm_e = 0;

void rm_set_e(int on) { g_rm_e = on != 0; }

static const SourceLocation *g_rm_source;

void rm_set_source(const SourceLocation *src) { g_rm_source = src; }

static unsigned g_rm_site;

void rm_set_site(unsigned site) { g_rm_site = site; }

int rm_e(void) { return g_rm_e; }

static MTLC_THREAD_LOCAL int g_rm_soft = 0;

void rm_set_soft(int level) { g_rm_soft = level; }

int rm_soft(void) { return g_rm_soft != 0; }

int rm_soft_mul(void) { return g_rm_soft > 1; }

int rm_pool_size(void) { return g_rm_e ? RM_E_POOL : RM_POOL; }

int rm_init(RmFunc *m) {
  memset(m, 0, sizeof(*m));
  m->nvreg = RM_VREG0;
  m->cap = 256;
  m->code = malloc((size_t)m->cap * sizeof(*m->code));
  return m->code != NULL;
}

void rm_free(RmFunc *m) {
  free(m->code);
  free(m->origin);
  free(m->objs);
  free(m->color);
  memset(m, 0, sizeof(*m));
}

static int rm_grow(RmFunc *m) {
  RmInst *grown;
  int cap;
  if (m->count < m->cap) {
    return 1;
  }
  if (m->cap >= RM_MAX_CODE) {
    m->failed = 1;
    return 0;
  }
  cap = m->cap * 2;
  grown = realloc(m->code, (size_t)cap * sizeof(*grown));
  if (!grown) {
    m->failed = 1;
    return 0;
  }
  m->code = grown;
  m->cap = cap;
  return 1;
}

static void rm_blank(RmInst *in, RmKind kind) {
  memset(in, 0, sizeof(*in));
  in->kind = (unsigned char)kind;
  in->rd = RM_NONE;
  in->rs1 = RM_NONE;
  in->rs2 = RM_NONE;
  in->obj = RM_NONE;
}

RmInst *rm_push(RmFunc *m, RmKind kind) {
  RmInst *in;
  if (m->failed || !rm_grow(m)) {
    return NULL;
  }
  in = &m->code[m->count++];
  rm_blank(in, kind);
  in->src = g_rm_source;
  in->site = g_rm_site;
  return in;
}

int rm_insert(RmFunc *m, int at, const RmInst *in) {
  if (m->failed || !rm_grow(m)) {
    return 0;
  }
  memmove(&m->code[at + 1], &m->code[at],
          (size_t)(m->count - at) * sizeof(*m->code));
  m->code[at] = *in;
  m->count++;
  return 1;
}

int rm_vreg_like(RmFunc *m, int origin) {
  int index = m->nvreg - RM_VREG0;
  if (m->nvreg - RM_VREG0 >= RM_MAX_SELECT) {
    m->failed = 1;
    return RM_NONE;
  }
  if (index >= m->origin_cap) {
    int cap = m->origin_cap ? m->origin_cap * 2 : 256;
    int *grown = realloc(m->origin, (size_t)cap * sizeof(*grown));
    if (!grown) {
      m->failed = 1;
      return RM_NONE;
    }
    m->origin = grown;
    m->origin_cap = cap;
  }
  m->origin[index] = origin < 0 ? m->nvreg : origin;
  return m->nvreg++;
}

int rm_vreg(RmFunc *m) { return rm_vreg_like(m, RM_NONE); }

int rm_origin(const RmFunc *m, int reg) {
  if (!rm_is_vreg(reg)) {
    return reg;
  }
  return m->origin[reg - RM_VREG0];
}

int rm_object(RmFunc *m, int size, int align, RmObjKind kind) {
  RmObj *o;
  if (m->nobj == m->obj_cap) {
    int cap = m->obj_cap ? m->obj_cap * 2 : 16;
    RmObj *grown = realloc(m->objs, (size_t)cap * sizeof(*grown));
    if (!grown) {
      m->failed = 1;
      return RM_NONE;
    }
    m->objs = grown;
    m->obj_cap = cap;
  }
  o = &m->objs[m->nobj];
  o->size = size;
  o->align = align < 1 ? 1 : align;
  o->offset = 0;
  o->kind = kind;
  return m->nobj++;
}

int rm_label(RmFunc *m) { return m->nlabel++; }

int rm_is_vreg(int reg) { return reg >= RM_VREG0; }

int rm_in_pool(int reg) {
  return reg >= 0 && reg < 32 && ((rm_pool_mask() >> reg) & 1u);
}

int rm_node(int reg) { return reg >= RM_VREG0 ? reg - 32 : reg; }

int rm_node_reg(int node) { return node >= 32 ? node + 32 : node; }

int rm_node_count(const RmFunc *m) { return m->nvreg - 32; }

uint32_t rm_caller_saved_mask(void) {
  return g_rm_e ? RM_E_CALLER_MASK : RM_CALLER_MASK;
}

uint32_t rm_pool_mask(void) { return g_rm_e ? RM_E_POOL_MASK : RM_POOL_MASK; }

static int rm_put(int *out, int n, int reg) {
  if (reg >= 0 && (reg < 32 || reg >= 64)) {
    out[n++] = reg;
  }
  return n;
}

static int rm_mask_regs(uint32_t mask, int *out, int n) {
  int r;
  for (r = 0; r < 32; r++) {
    if ((mask >> r) & 1u) {
      out[n++] = r;
    }
  }
  return n;
}

static RiscvFormat rm_format(const RmInst *in) {
  const RiscvOpInfo *info = riscv_op_info((RiscvOp)in->op);
  return info ? info->format : RISCV_FMT_FIXED;
}

static int rm_op_uses(const RmInst *in, int *out) {
  int n = 0;
  switch (rm_format(in)) {
  case RISCV_FMT_R:
    n = rm_put(out, n, in->rs1);
    return rm_put(out, n, in->rs2);
  case RISCV_FMT_I:
  case RISCV_FMT_SHIFT:
  case RISCV_FMT_UNARY:
    return rm_put(out, n, in->rs1);
  case RISCV_FMT_LOAD:
  case RISCV_FMT_FLOAD:
    return in->obj >= 0 ? 0 : rm_put(out, n, in->rs1);
  case RISCV_FMT_S:
  case RISCV_FMT_FSTORE:
    n = rm_put(out, n, in->rs2);
    return in->obj >= 0 ? n : rm_put(out, n, in->rs1);
  case RISCV_FMT_FR:
  case RISCV_FMT_FRN:
    n = rm_put(out, n, in->rs1);
    return rm_put(out, n, in->rs2);
  case RISCV_FMT_FUNARY:
    return rm_put(out, n, in->rs1);
  case RISCV_FMT_FUNARYN:
    n = rm_put(out, n, in->rs1);
    return in->op == RISCV_OP_FMV_D_X ? rm_put(out, n, in->rs2) : n;
  default:
    return 0;
  }
}

int rm_uses(const RmInst *in, int *out) {
  int n = 0;
  switch (in->kind) {
  case RM_OP:
    return rm_op_uses(in, out);
  case RM_MV:
  case RM_EXT:
    return rm_put(out, n, in->rs1);
  case RM_STORE_SYM:
    return rm_put(out, n, in->rs2);
  case RM_CALL:
    n = rm_mask_regs(in->use_mask, out, n);
    n = rm_put(out, n, in->rs1);
    return rm_put(out, n, in->rs2);
  case RM_RET:
    return rm_mask_regs(in->use_mask, out, n);
  case RM_BRANCH:
    n = rm_put(out, n, in->rs1);
    return rm_put(out, n, in->rs2);
  default:
    return 0;
  }
}

int rm_defs(const RmInst *in, int *out) {
  RiscvFormat format;
  switch (in->kind) {
  case RM_OP:
    format = rm_format(in);
    if (format == RISCV_FMT_S || format == RISCV_FMT_FIXED ||
        format == RISCV_FMT_B || format == RISCV_FMT_FSTORE) {
      return 0;
    }
    return rm_put(out, 0, in->rd);
  case RM_CALL:
  case RM_ENTRY:
    return rm_mask_regs(in->def_mask, out, 0);
  case RM_RET:
  case RM_LABEL:
  case RM_JUMP:
  case RM_BRANCH:
    return 0;
  default:
    return rm_put(out, 0, in->rd);
  }
}

int rm_has_effect(const RmInst *in) {
  RiscvFormat format;
  if (in->flags & RM_F_VOLATILE) {
    return 1;
  }
  switch (in->kind) {
  case RM_OP:
    format = rm_format(in);
    return format == RISCV_FMT_S || format == RISCV_FMT_FIXED ||
           format == RISCV_FMT_FSTORE;
  case RM_STORE_SYM:
  case RM_CALL:
  case RM_RET:
  case RM_LABEL:
  case RM_JUMP:
  case RM_BRANCH:
  case RM_ENTRY:
    return 1;
  default:
    return 0;
  }
}

int rm_keep_part(const RmInst *in) {
  if (in->kind != RM_CALL || !in->sym || !(in->flags & RM_F_ROUTINE)) {
    return RM_KEEP_NONE;
  }
  if (strcmp(in->sym, RV_KEEP_BEGIN) == 0) {
    return RM_KEEP_BEGIN;
  }
  if (strcmp(in->sym, RV_KEEP_ARG) == 0) {
    return RM_KEEP_ARG;
  }
  return strcmp(in->sym, RV_KEEP_FILL_NAME) == 0 ||
                 strcmp(in->sym, RV_KEEP_COPY_NAME) == 0
             ? RM_KEEP_CALL
             : RM_KEEP_NONE;
}

int rm_ends_block(const RmInst *in) {
  return in->kind == RM_BRANCH || in->kind == RM_JUMP || in->kind == RM_RET;
}

void rm_compact(RmFunc *m) {
  int i;
  int j = 0;
  for (i = 0; i < m->count; i++) {
    if (!(m->code[i].flags & RM_F_DEAD)) {
      m->code[j++] = m->code[i];
    }
  }
  m->count = j;
}

static const char *rm_reg_text(const RmFunc *m, int reg, char *buf,
                               size_t size) {
  if (reg < 0) {
    return "-";
  }
  if (reg >= 32 && reg < 64) {
    return riscv_freg_name(reg - 32);
  }
  if (!rm_is_vreg(reg)) {
    return riscv_reg_name(reg);
  }
  if (m->color && m->color[reg - RM_VREG0] >= 0) {
    snprintf(buf, size, "v%d=%s", reg,
             riscv_reg_name(m->color[reg - RM_VREG0]));
  } else {
    snprintf(buf, size, "v%d", reg);
  }
  return buf;
}

static const char *const rm_kind_names[] = {
    "op",   "li",       "mv",        "ext",  "sym", "func",  "str",    "frame",
    "lsym", "ssym",     "call",      "ret",  "label", "jump", "branch", "entry",
    "table"};

static void rm_dump_inst(const RmFunc *m, int i, const RmInst *in) {
  char a[32];
  char b[32];
  char c[32];
  const RiscvOpInfo *info = riscv_op_info((RiscvOp)in->op);
  fprintf(stderr, "  %4d %-6s %-6s %s, %s, %s imm=%lld obj=%d", i,
          rm_kind_names[in->kind],
          in->kind == RM_OP || in->kind == RM_BRANCH ||
                  in->kind == RM_LOAD_SYM || in->kind == RM_STORE_SYM
              ? (info ? info->mnemonic : "?")
              : "",
          rm_reg_text(m, in->rd, a, sizeof(a)),
          rm_reg_text(m, in->rs1, b, sizeof(b)),
          rm_reg_text(m, in->rs2, c, sizeof(c)), (long long)in->imm, in->obj);
  if (in->sym) {
    fprintf(stderr, " sym=%s", in->sym);
  }
  if (in->use_mask || in->def_mask) {
    fprintf(stderr, " use=%08x def=%08x", in->use_mask, in->def_mask);
  }
  if (in->flags) {
    fprintf(stderr, " flags=%x w=%d", in->flags, in->width);
  }
  fputc('\n', stderr);
}

void rm_dump(const RmFunc *m, const char *title, const char *name) {
  int i;
  fprintf(stderr, "mir %s %s: %d instructions, %d vregs, %d objects\n", title,
          name, m->count, m->nvreg - RM_VREG0, m->nobj);
  for (i = 0; i < m->count; i++) {
    rm_dump_inst(m, i, &m->code[i]);
  }
}

static void *rm_dup(const void *from, size_t bytes) {
  void *to = malloc(bytes ? bytes : 1);
  if (to && bytes) {
    memcpy(to, from, bytes);
  }
  return to;
}

int rm_copy(RmFunc *to, const RmFunc *from) {
  *to = *from;
  to->code = rm_dup(from->code, (size_t)from->cap * sizeof(*from->code));
  to->origin = rm_dup(from->origin, (size_t)from->origin_cap * sizeof(int));
  to->objs = rm_dup(from->objs, (size_t)from->obj_cap * sizeof(*from->objs));
  to->color = NULL;
  if (!to->code || !to->origin || !to->objs) {
    rm_free(to);
    return 0;
  }
  return 1;
}

static int rm_renamed(const int *map, int reg) {
  return rm_is_vreg(reg) ? map[reg - RM_VREG0] : reg;
}

int rm_renumber(RmFunc *m) {
  int count = m->nvreg - RM_VREG0;
  int *map = malloc(((size_t)count + 1) * sizeof(int));
  int next = RM_VREG0;
  int i;
  if (!map) {
    return 0;
  }
  for (i = 0; i < count; i++) {
    map[i] = RM_NONE;
  }
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    int *fields[3];
    int k;
    fields[0] = &in->rd;
    fields[1] = &in->rs1;
    fields[2] = &in->rs2;
    for (k = 0; k < 3; k++) {
      int r = *fields[k];
      if (rm_is_vreg(r) && map[r - RM_VREG0] == RM_NONE) {
        map[r - RM_VREG0] = next++;
      }
      *fields[k] = rm_renamed(map, r);
    }
  }
  for (i = 0; i < next - RM_VREG0; i++) {
    m->origin[i] = i + RM_VREG0;
  }
  for (i = 0; i < RM_ARG_FACTS; i++) {
    m->args.vreg[i] = rm_is_vreg(m->args.vreg[i])
                          ? map[m->args.vreg[i] - RM_VREG0]
                          : RM_NONE;
  }
  m->nvreg = next;
  free(map);
  return 1;
}
