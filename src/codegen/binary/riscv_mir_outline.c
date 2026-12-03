#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_mir_objective.h"
#include "codegen/binary/riscv_mir_prog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RM_OUTLINE_LONGEST 24
#define RM_OUTLINE_CALL 4
#define RM_OUTLINE_RETURN 2
#define RM_OUTLINE_REACH 1900

typedef struct {
  RmInst inst;
  uint64_t hash;
  size_t fn;
  int at;
  int bytes;
  int ok;
  int tail;
  int end;
  int used;
  size_t after;
} RmFlat;

typedef struct {
  uint64_t hash;
  size_t start;
} RmWindow;

typedef struct {
  RvProgram *p;
  RmProgram *prog;
  RmFlat *flat;
  size_t count;
  size_t cap;
  RmWindow *win;
  int compressed;
  size_t *rest;
} RmOutliner;

static int rm_ol_color(const RmFunc *m, int reg) {
  return rm_is_vreg(reg) ? m->color[reg - RM_VREG0] : reg;
}

static int rm_ol_kind_ok(const RmInst *in) {
  switch (in->kind) {
  case RM_OP: {
    RiscvFormat f = riscv_op_info((RiscvOp)in->op)->format;
    return f == RISCV_FMT_R || f == RISCV_FMT_I || f == RISCV_FMT_SHIFT ||
           f == RISCV_FMT_LOAD || f == RISCV_FMT_S || f == RISCV_FMT_U ||
           f == RISCV_FMT_UNARY;
  }
  case RM_MV:
    return in->rd < 32 || in->rd >= 64;
  case RM_LI:
  case RM_EXT:
  case RM_SYM:
  case RM_LOAD_SYM:
  case RM_STORE_SYM:
  case RM_FRAME:
  case RM_STR:
    return 1;
  default:
    return 0;
  }
}

static int rm_ol_resolve(const RmFunc *m, const RmInst *in, RmInst *out) {
  *out = *in;
  out->rd = rm_ol_color(m, in->rd);
  out->rs1 = rm_ol_color(m, in->rs1);
  out->rs2 = rm_ol_color(m, in->rs2);
  out->flags &= (unsigned char)~(RM_F_SPILL | RM_F_RELOAD);
  if (in->kind == RM_FRAME) {
    int64_t at = (int64_t)m->objs[in->obj].offset + in->imm;
    if (at < -2048 || at > 2047) {
      return 0;
    }
    out->kind = RM_OP;
    out->op = RISCV_OP_ADDI;
    out->rs1 = RISCV_SP;
    out->imm = at;
    out->obj = RM_NONE;
  } else if (in->kind == RM_OP && in->obj >= 0) {
    out->imm = (int64_t)m->objs[in->obj].offset + in->imm;
    out->rs1 = RISCV_SP;
    out->obj = RM_NONE;
  }
  return out->rd != RISCV_RA && out->rd != RISCV_SP &&
         out->rs1 != RISCV_RA && out->rs2 != RISCV_RA &&
         out->rs2 != RISCV_SP && out->rd != RISCV_GP && out->rd != RISCV_TP;
}

static int rm_ol_text(const char *a, const char *b) {
  if (!a || !b) {
    return a == b;
  }
  return strcmp(a, b) == 0;
}

static int rm_ol_string(const IROperand *a, const IROperand *b) {
  size_t la;
  if (!a || !b || !a->name || !b->name) {
    return a == b;
  }
  la = ir_operand_string_length(a);
  return a->kind == b->kind && la == ir_operand_string_length(b) &&
         memcmp(a->name, b->name, la) == 0;
}

static int rm_ol_same(const RmInst *a, const RmInst *b) {
  return a->kind == b->kind && a->op == b->op && a->flags == b->flags &&
         a->width == b->width && a->rd == b->rd && a->rs1 == b->rs1 &&
         a->rs2 == b->rs2 && a->imm == b->imm && a->obj == b->obj &&
         rm_ol_text(a->sym, b->sym) && rm_ol_string(a->str, b->str);
}

static uint64_t rm_ol_hash(const RmInst *in) {
  uint64_t h = 1469598103934665603ull;
  const char *s = in->sym;
  h = (h ^ ((uint64_t)in->kind << 16 | (uint64_t)in->op << 8 | in->width)) *
      1099511628211ull;
  h = (h ^ (uint64_t)(in->rd & 63) << 12 ^ (uint64_t)(in->rs1 & 63) << 6 ^
        (uint64_t)(in->rs2 & 63)) *
      1099511628211ull;
  h = (h ^ (uint64_t)in->imm) * 1099511628211ull;
  while (s && *s) {
    h = (h ^ (unsigned char)*s++) * 1099511628211ull;
  }
  return h;
}

static int rm_ol_push(RmOutliner *o, const RmFlat *f) {
  if (o->count == o->cap) {
    size_t cap = o->cap ? o->cap * 2 : 1024;
    RmFlat *grown = realloc(o->flat, cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    o->flat = grown;
    o->cap = cap;
  }
  o->flat[o->count++] = *f;
  return 1;
}

static int rm_ol_host(const RmPrepared *slot, RmWrap *w) {
  const RmFrame *fr = &slot->fr;
  if (slot->state != RM_PREP_READY || fr->frame == 0 || fr->handler ||
      (fr->ra_offset < 0 && fr->push == 0 && fr->routine == 0)) {
    return 0;
  }
  rm_wrap_plan(&slot->m, fr, w);
  return w->bare_ret < 0;
}

static int rm_ol_leaf(const RmPrepared *slot) {
  const RmFrame *fr = &slot->fr;
  return slot->state == RM_PREP_READY && fr->frame == 0 && !fr->handler &&
         fr->push == 0 && fr->routine == 0;
}

static int rm_ol_add_fn(RmOutliner *o, size_t fn) {
  RmPrepared *slot = &o->prog->fns[fn];
  RmWrap w;
  RmFlat f;
  RmBlocks b;
  int leaf = rm_ol_leaf(slot);
  int i;
  memset(&f, 0, sizeof(f));
  if (!leaf && !rm_ol_host(slot, &w)) {
    return 1;
  }
  if (!rm_blocks_build(&slot->m, &b)) {
    return 0;
  }
  for (i = leaf ? 0 : w.prologue_at; i < slot->m.count; i++) {
    const RmInst *in = &slot->m.code[i];
    int cool = b.depth[b.block_of[i]] == 0 ||
               rm_objective() == RM_OBJECTIVE_SIZE;
    memset(&f, 0, sizeof(f));
    f.fn = fn;
    f.at = i;
    f.after = o->rest[fn] + (size_t)(slot->m.count - i) * 4;
    if (leaf && in->kind == RM_RET) {
      f.end = cool;
      f.inst.kind = RM_RET;
      f.inst.rd = RM_NONE;
      f.inst.rs1 = RM_NONE;
      f.inst.rs2 = RM_NONE;
      f.inst.obj = RM_NONE;
    } else {
      f.ok = cool && rm_ol_kind_ok(in) &&
             rm_ol_resolve(&slot->m, in, &f.inst);
    }
    if (f.ok || f.end) {
      f.hash = rm_ol_hash(&f.inst);
      f.bytes = rm_emit_fragment_bytes(o->p, &o->p->fns[fn], &f.inst);
      f.ok = f.ok && f.bytes >= 0;
      f.end = f.end && f.bytes >= 0;
    }
    if (leaf) {
      f.tail = f.ok;
      f.ok = 0;
    }
    if (!rm_ol_push(o, &f)) {
      rm_blocks_free(&b);
      return 0;
    }
  }
  rm_blocks_free(&b);
  memset(&f, 0, sizeof(f));
  return rm_ol_push(o, &f);
}

static int rm_ol_window_cmp(const void *a, const void *b) {
  const RmWindow *x = (const RmWindow *)a;
  const RmWindow *y = (const RmWindow *)b;
  if (x->hash != y->hash) {
    return x->hash < y->hash ? -1 : 1;
  }
  return x->start < y->start ? -1 : x->start > y->start ? 1 : 0;
}

static int rm_ol_free_run(const RmOutliner *o, size_t start, int len) {
  const RmFlat *last = &o->flat[start + (size_t)len - 1];
  int tail = last->end;
  int k;
  for (k = 0; k < len; k++) {
    const RmFlat *f = &o->flat[start + k];
    if (f->used || (tail ? (k + 1 < len && !f->tail) : !f->ok)) {
      return 0;
    }
  }
  return 1;
}

static int rm_ol_equal(const RmOutliner *o, size_t a, size_t b, int len) {
  int k;
  for (k = 0; k < len; k++) {
    if (!rm_ol_same(&o->flat[a + k].inst, &o->flat[b + k].inst)) {
      return 0;
    }
  }
  return 1;
}

static size_t rm_ol_windows(RmOutliner *o, int len) {
  size_t n = 0;
  size_t i;
  for (i = 0; i + (size_t)len <= o->count; i++) {
    uint64_t h = 1469598103934665603ull;
    int k;
    if (!rm_ol_free_run(o, i, len)) {
      continue;
    }
    for (k = 0; k < len; k++) {
      h = (h ^ o->flat[i + k].hash) * 1099511628211ull;
    }
    o->win[n].hash = h;
    o->win[n++].start = i;
  }
  qsort(o->win, n, sizeof(*o->win), rm_ol_window_cmp);
  return n;
}

static int rm_ol_fragment(RmOutliner *o, const size_t *starts, int n,
                          int len) {
  RmProgram *prog = o->prog;
  RmFragment *frag;
  int k;
  int j;
  if (prog->fragment_count == prog->fragment_cap) {
    int cap = prog->fragment_cap ? prog->fragment_cap * 2 : 16;
    RmFragment *grown = realloc(prog->fragments, (size_t)cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    prog->fragments = grown;
    prog->fragment_cap = cap;
  }
  frag = &prog->fragments[prog->fragment_count];
  memset(frag, 0, sizeof(*frag));
  frag->code = malloc((size_t)len * sizeof(RmInst));
  if (!frag->code) {
    return 0;
  }
  frag->count = len;
  frag->fn = o->flat[starts[0]].fn;
  frag->label = riscv_new_label(o->p->e);
  for (k = 0; k < len; k++) {
    frag->code[k] = o->flat[starts[0] + k].inst;
  }
  for (j = 0; j < n; j++) {
    RmFlat *first = &o->flat[starts[j]];
    if (!rm_site_add(&prog->fns[first->fn], first->at, len,
                     prog->fragment_count)) {
      return 0;
    }
    for (k = 0; k < len; k++) {
      o->flat[starts[j] + k].used = 1;
    }
  }
  prog->fragment_count++;
  return frag->label >= 0;
}

static int rm_ol_group(RmOutliner *o, size_t from, size_t to, int len) {
  size_t *pick = malloc((to - from) * sizeof(size_t));
  size_t i;
  int n = 0;
  int bytes = 0;
  int tail;
  int call = 0;
  int k;
  int ok = 1;
  if (!pick) {
    return 0;
  }
  for (i = from; i < to; i++) {
    size_t s = o->win[i].start;
    if (rm_ol_free_run(o, s, len) &&
        (n == 0 || (s >= pick[n - 1] + (size_t)len &&
                    rm_ol_equal(o, pick[0], s, len)))) {
      pick[n++] = s;
    }
  }
  for (k = 0; n > 0 && k < len; k++) {
    bytes += o->flat[pick[0] + k].bytes;
  }
  tail = n > 0 && o->flat[pick[0] + len - 1].end;
  for (k = 0; k < n; k++) {
    call += o->compressed && (tail || o->p->xlen == 32) &&
                    o->flat[pick[k]].after <= RM_OUTLINE_REACH
                ? 2
                : RM_OUTLINE_CALL;
  }
  if (n >= 2 && (n - 1) * bytes - call - (tail ? 0 : RM_OUTLINE_RETURN) > 0) {
    ok = rm_ol_fragment(o, pick, n, len);
  }
  free(pick);
  return ok;
}

static int rm_ol_length(RmOutliner *o, int len) {
  size_t n = rm_ol_windows(o, len);
  size_t i = 0;
  while (i < n) {
    size_t j = i + 1;
    while (j < n && o->win[j].hash == o->win[i].hash) {
      j++;
    }
    if (j - i >= 2 && !rm_ol_group(o, i, j, len)) {
      return 0;
    }
    i = j;
  }
  return 1;
}

static int rm_ol_site_cmp(const void *a, const void *b) {
  const RmSite *x = (const RmSite *)a;
  const RmSite *y = (const RmSite *)b;
  return x->at - y->at;
}

int rm_site_add(RmPrepared *slot, int at, int length, int fragment) {
  if (slot->site_count == slot->site_cap) {
    int cap = slot->site_cap ? slot->site_cap * 2 : 8;
    RmSite *grown = realloc(slot->sites, (size_t)cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    slot->sites = grown;
    slot->site_cap = cap;
  }
  slot->sites[slot->site_count].at = at;
  slot->sites[slot->site_count].length = length;
  slot->sites[slot->site_count].fragment = fragment;
  slot->site_count++;
  return 1;
}

static int rm_hold_reg(const RmFunc *m, int reg) {
  int c = rm_ol_color(m, reg);
  return c != RISCV_RA && c != RISCV_SP;
}

static int rm_hold_inst(const RmFunc *m, const RmInst *in) {
  switch (in->kind) {
  case RM_CALL:
  case RM_LABEL:
  case RM_JUMP:
  case RM_BRANCH:
  case RM_RET:
  case RM_ENTRY:
    return 0;
  default:
    return rm_hold_reg(m, in->rd) && rm_ol_color(m, in->rs1) != RISCV_RA &&
           rm_hold_reg(m, in->rs2);
  }
}

static int rm_hold_tail(const RvProgram *p, const RmPrepared *slot,
                        const RmSite *site, const RmFragment *frag) {
  int k;
  if (!rm_ol_leaf(slot) || site->at + site->length > slot->m.count ||
      site->length != frag->count ||
      slot->m.code[site->at + site->length - 1].kind != RM_RET) {
    return 0;
  }
  for (k = 0; k + 1 < site->length; k++) {
    const RmInst *in = &slot->m.code[site->at + k];
    RmInst got;
    if (!rm_hold_inst(&slot->m, in) || !rm_ol_resolve(&slot->m, in, &got) ||
        !rm_ol_same(&got, &frag->code[k])) {
      return 0;
    }
  }
  (void)p;
  return 1;
}

int rm_outline_tail(const RvProgram *p, int fragment) {
  RmProgram *prog = rm_program(p);
  return prog && fragment >= 0 && fragment < prog->fragment_count &&
         prog->fragments[fragment].count > 0 &&
         prog->fragments[fragment]
                 .code[prog->fragments[fragment].count - 1]
                 .kind == RM_RET;
}

static int rm_hold_host(const RmPrepared *slot, const RmSite *site) {
  const RmFrame *fr = &slot->fr;
  RmWrap w;
  int saves_ra = fr->frame > 0 &&
                 (fr->ra_offset >= 0 || fr->push > 0 || fr->routine > 0);
  rm_wrap_plan(&slot->m, fr, &w);
  return saves_ra && w.bare_ret < 0 && site->at >= w.prologue_at;
}

static int rm_outline_hold(RvProgram *p, RmProgram *prog) {
  size_t fn;
  for (fn = 0; fn < prog->count; fn++) {
    RmPrepared *slot = &prog->fns[fn];
    RmWrap w;
    int s;
    for (s = 0; s < slot->site_count; s++) {
      const RmSite *site = &slot->sites[s];
      const RmFragment *frag = &prog->fragments[site->fragment];
      int k;
      int tail = frag->count > 0 && frag->code[frag->count - 1].kind == RM_RET;
      int ok = !tail && rm_hold_host(slot, site) &&
               site->length == frag->count &&
               site->at + site->length <= slot->m.count;
      (void)w;
      if (tail) {
        ok = rm_hold_tail(p, slot, site, frag);
      }
      for (k = 0; !tail && ok && k < site->length; k++) {
        const RmInst *in = &slot->m.code[site->at + k];
        RmInst got;
        ok = rm_hold_inst(&slot->m, in) &&
             rm_ol_resolve(&slot->m, in, &got) &&
             rm_ol_same(&got, &frag->code[k]);
      }
      if (!ok) {
        riscv_fail(p->e,
                   "'%s': the allocation check failed: the outlined "
                   "sequence at %d does not match its fragment or the "
                   "function does not keep ra",
                   p->fns[fn].fn->name, site->at);
        return 0;
      }
    }
  }
  return 1;
}

static size_t *rm_ol_rest(const RmProgram *prog) {
  size_t *rest = malloc((prog->count + 1) * sizeof(size_t));
  size_t sum = 0;
  size_t fn = prog->count;
  if (!rest) {
    return NULL;
  }
  rest[fn] = 0;
  while (fn-- > 0) {
    rest[fn] = sum;
    if (prog->fns[fn].state == RM_PREP_READY) {
      sum += (size_t)prog->fns[fn].m.count * 4;
    }
  }
  return rest;
}

int rm_outline(RvProgram *p, RmProgram *prog) {
  RmOutliner o;
  size_t fn;
  int len;
  int ok = 1;
  memset(&o, 0, sizeof(o));
  o.p = p;
  o.prog = prog;
  o.compressed = (riscv_emit_extensions(p->e) & RISCV_EXT_C) != 0;
  o.rest = rm_ol_rest(prog);
  ok = o.rest != NULL;
  for (fn = 0; ok && fn < prog->count; fn++) {
    ok = rm_ol_add_fn(&o, fn);
  }
  o.win = ok ? malloc((o.count + 1) * sizeof(*o.win)) : NULL;
  ok = ok && o.win;
  for (len = RM_OUTLINE_LONGEST; ok && len >= 2; len--) {
    ok = rm_ol_length(&o, len);
  }
  for (fn = 0; ok && fn < prog->count; fn++) {
    RmPrepared *slot = &prog->fns[fn];
    if (slot->site_count > 1) {
      qsort(slot->sites, (size_t)slot->site_count, sizeof(RmSite),
            rm_ol_site_cmp);
    }
  }
  free(o.flat);
  free(o.win);
  free(o.rest);
  {
    long long count = prog->fragment_count;
    rv_fact(p->mir_report > 0, RV_FACT_OUTLINE, NULL, NULL, &count, 1,
            "riscv-outline fragments=%d\n", prog->fragment_count);
  }
  return ok && (!p->mir_check || rm_outline_hold(p, prog));
}

const RmSite *rm_site_at(const RvProgram *p, const RvFnInfo *info, int at) {
  RmProgram *prog = rm_program(p);
  const RmPrepared *slot;
  int lo = 0;
  int hi;
  if (!prog || p->mir_dry || info < p->fns || info >= p->fns + prog->count) {
    return NULL;
  }
  slot = &prog->fns[info - p->fns];
  hi = slot->site_count - 1;
  while (lo <= hi) {
    int mid = (lo + hi) / 2;
    if (slot->sites[mid].at == at) {
      return &slot->sites[mid];
    }
    if (slot->sites[mid].at < at) {
      lo = mid + 1;
    } else {
      hi = mid - 1;
    }
  }
  return NULL;
}

int rm_outline_label(const RvProgram *p, int fragment) {
  RmProgram *prog = rm_program(p);
  return prog && fragment >= 0 && fragment < prog->fragment_count
             ? prog->fragments[fragment].label
             : -1;
}

int rm_outline_emit(RvProgram *p, RmProgram *prog) {
  int k;
  for (k = 0; k < prog->fragment_count; k++) {
    RmFragment *frag = &prog->fragments[k];
    int tail = frag->count > 0 && frag->code[frag->count - 1].kind == RM_RET;
    if (!riscv_bind_label(p->e, frag->label) ||
        !rm_emit_fragment(p, &p->fns[frag->fn], frag->code, frag->count) ||
        (!tail &&
         !riscv_emit_i(p->e, RISCV_OP_JALR, RISCV_ZERO, RISCV_RA, 0))) {
      return 0;
    }
  }
  return 1;
}

void rm_outline_free(RmProgram *prog) {
  size_t fn;
  int k;
  for (k = 0; k < prog->fragment_count; k++) {
    free(prog->fragments[k].code);
  }
  free(prog->fragments);
  for (fn = 0; fn < prog->count; fn++) {
    free(prog->fns[fn].sites);
  }
}
