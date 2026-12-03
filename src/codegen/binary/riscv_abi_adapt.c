#include "codegen/binary/riscv_ir_internal.h"
#include "common.h"
#include "string_intern.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RA_MAX 24
#define RA_REGS 8

enum { RA_A, RA_F, RA_STACK };

typedef struct {
  int where;
  int reg;
  int off;
  int img;
  int bytes;
  int sign;
} RaPart;

typedef struct {
  int count;
  int by_ref;
  RaPart part[2];
} RaLoc;

typedef struct {
  int sret;
  int count;
  int stack;
  int uses_f;
  int ret_size;
  RaLoc ret;
  RaLoc arg[RA_MAX];
  int size[RA_MAX];
} RaPlan;

typedef struct {
  int flt;
  int off;
  int width;
  int sign;
} RaLeaf;

typedef struct {
  int leaves;
  int floats;
  int bad;
  RaLeaf leaf[3];
} RaFlat;

typedef struct {
  const RiscvAbi *abi;
  int w;
  int flen;
} RaConv;

typedef struct {
  char *text;
  size_t used;
  size_t cap;
  int ok;
  int w;
} RaText;

typedef struct {
  const MtlcType *ret;
  const MtlcType *const *params;
  int count;
  int fixed;
} RaSig;

static void ra_put(RaText *t, const char *fmt, ...) {
  va_list ap;
  int n;
  if (!t->ok) {
    return;
  }
  if (t->cap - t->used < 160) {
    size_t cap = t->cap * 2 + 1024;
    char *grown = realloc(t->text, cap);
    if (!grown) {
      t->ok = 0;
      return;
    }
    t->text = grown;
    t->cap = cap;
  }
  va_start(ap, fmt);
  n = vsnprintf(t->text + t->used, t->cap - t->used, fmt, ap);
  va_end(ap);
  if (n < 0 || (size_t)n >= t->cap - t->used) {
    t->ok = 0;
    return;
  }
  t->used += (size_t)n;
}

static int ra_round(int v, int a) { return (v + a - 1) / a * a; }

static int ra_scalar(const RaConv *c, const MtlcType *t, int *sign) {
  int is_unsigned = 0;
  int width;
  if (mtlc_type_is_float(t)) {
    *sign = 1;
    return t->kind == MTLC_TYPE_FLOAT64 ? 8 : 4;
  }
  width = rv_scalar_width(t, c->w, &is_unsigned);
  *sign = !is_unsigned || width == 4;
  return width;
}

static void ra_leaf(RaFlat *fl, int flt, int off, int width, int sign) {
  if (fl->leaves < 3) {
    fl->leaf[fl->leaves].flt = flt;
    fl->leaf[fl->leaves].off = off;
    fl->leaf[fl->leaves].width = width;
    fl->leaf[fl->leaves].sign = sign;
  }
  fl->leaves++;
  fl->floats += flt;
}

static void ra_flatten(const RaConv *c, const MtlcType *t, int off,
                       RaFlat *fl, int depth) {
  size_t i;
  int sign = 0;
  if (!t || depth > 8 || fl->leaves > 2) {
    fl->bad = 1;
    return;
  }
  if (t->kind == MTLC_TYPE_FLOAT16 || t->kind == MTLC_TYPE_BFLOAT16) {
    fl->bad = 2;
  } else if (t->kind == MTLC_TYPE_FLOAT32 || t->kind == MTLC_TYPE_FLOAT64) {
    ra_leaf(fl, 1, off, t->kind == MTLC_TYPE_FLOAT32 ? 4 : 8, 0);
  } else if (t->kind == MTLC_TYPE_STRUCT && t->field_types &&
             t->field_offsets) {
    for (i = 0; i < t->field_count; i++) {
      ra_flatten(c, t->field_types[i], off + (int)t->field_offsets[i], fl,
                 depth + 1);
    }
  } else if (t->kind == MTLC_TYPE_ARRAY && t->base_type &&
             t->array_size <= 2) {
    int step = rv_type_size(t->base_type, c->w);
    for (i = 0; i < t->array_size; i++) {
      ra_flatten(c, t->base_type, off + (int)i * step, fl, depth + 1);
    }
  } else if (rv_type_is_aggregate(t)) {
    fl->bad = 1;
  } else {
    int width = ra_scalar(c, t, &sign);
    ra_leaf(fl, 0, off, width, sign);
  }
}

static int ra_eligible(const RaConv *c, const RaFlat *fl) {
  int i;
  if (fl->bad || fl->leaves < 1 || fl->leaves > 2 || fl->floats < 1) {
    return 0;
  }
  for (i = 0; i < fl->leaves; i++) {
    const RaLeaf *l = &fl->leaf[i];
    if (l->flt ? l->width * 8 > c->flen : l->width > c->w) {
      return 0;
    }
  }
  return 1;
}

static void ra_spec(const RaConv *c, const MtlcType *t, int variadic,
                    RiscvArgSpec *spec) {
  int sign = 0;
  if (rv_type_is_aggregate(t)) {
    spec->size = rv_type_size(t, c->w);
    spec->alignment = rv_type_alignment(t, c->w);
  } else {
    int width = ra_scalar(c, t, &sign);
    spec->size = width > c->w ? width : c->w;
    spec->alignment = spec->size;
  }
  if (spec->size <= 0) {
    spec->size = 1;
  }
  if (spec->alignment <= 0) {
    spec->alignment = 1;
  }
  spec->is_variadic = variadic;
}

static void ra_part(RaLoc *loc, int where, int reg, int off, int img,
                    int bytes, int sign) {
  RaPart *p = &loc->part[loc->count++];
  p->where = where;
  p->reg = reg;
  p->off = off;
  p->img = img;
  p->bytes = bytes;
  p->sign = sign;
}

static void ra_from_int(const RaConv *c, const MtlcType *t,
                        const RiscvArgLocation *in, RaLoc *loc) {
  int w = c->w;
  int sign = 1;
  int width = w;
  memset(loc, 0, sizeof(*loc));
  if (!rv_type_is_aggregate(t)) {
    width = ra_scalar(c, t, &sign);
    width = width > w ? w : width;
  }
  loc->by_ref = in->by_reference;
  if (in->by_reference) {
    width = w;
    sign = 0;
  }
  switch (in->kind) {
  case RISCV_ARG_IN_REGISTER:
    ra_part(loc, RA_A, in->reg, 0, 0, w, sign);
    loc->part[0].bytes = width;
    break;
  case RISCV_ARG_IN_REGISTER_PAIR:
    ra_part(loc, RA_A, in->reg, 0, 0, w, 1);
    ra_part(loc, RA_A, in->reg_high, 0, w, w, 1);
    break;
  case RISCV_ARG_SPLIT_REGISTER_STACK:
    ra_part(loc, RA_A, in->reg, 0, 0, w, 1);
    ra_part(loc, RA_STACK, 0, in->stack_offset, w, w, 1);
    break;
  default:
    ra_part(loc, RA_STACK, 0, in->stack_offset, 0, width, sign);
    if (in->stack_size > w && !in->by_reference) {
      ra_part(loc, RA_STACK, 0, in->stack_offset + w, w, w, 1);
    }
    break;
  }
}

static int ra_try_float(RaConv *c, RiscvArgState *st, int *next_f,
                        const RaFlat *fl, RaLoc *loc) {
  int need_f = fl->floats;
  int need_a = fl->leaves - fl->floats;
  int i;
  if (*next_f + need_f > RA_REGS ||
      st->next_reg + need_a > st->abi->arg_reg_count) {
    return 0;
  }
  memset(loc, 0, sizeof(*loc));
  for (i = 0; i < fl->leaves; i++) {
    const RaLeaf *l = &fl->leaf[i];
    if (l->flt) {
      ra_part(loc, RA_F, (*next_f)++, 0, l->off, l->width, 0);
    } else {
      ra_part(loc, RA_A, st->abi->arg_regs[st->next_reg++], 0, l->off,
              l->width, l->sign);
    }
  }
  (void)c;
  return 1;
}

static int ra_place_arg(RaConv *c, RiscvArgState *st, int *next_f,
                        const MtlcType *t, int variadic, RaLoc *loc,
                        int *uses_f) {
  RiscvArgSpec spec;
  RiscvArgLocation where;
  RaFlat fl;
  memset(&fl, 0, sizeof(fl));
  ra_flatten(c, t, 0, &fl, 0);
  if (fl.bad == 2) {
    return 0;
  }
  if (c->flen && !variadic && ra_eligible(c, &fl) &&
      ra_try_float(c, st, next_f, &fl, loc)) {
    *uses_f = 1;
    return 1;
  }
  ra_spec(c, t, variadic, &spec);
  memset(&where, 0, sizeof(where));
  riscv_arg_place(st, &spec, &where);
  ra_from_int(c, t, &where, loc);
  return 1;
}

static void ra_place_ret(RaConv *c, const MtlcType *t, RaPlan *pl) {
  RaFlat fl;
  int i;
  int sign = 1;
  memset(&fl, 0, sizeof(fl));
  memset(&pl->ret, 0, sizeof(pl->ret));
  if (!t || t->kind == MTLC_TYPE_VOID) {
    return;
  }
  ra_flatten(c, t, 0, &fl, 0);
  pl->ret_size = rv_type_is_aggregate(t) ? rv_type_size(t, c->w) : 0;
  if (c->flen && ra_eligible(c, &fl)) {
    int next_f = 0;
    for (i = 0; i < fl.leaves; i++) {
      const RaLeaf *l = &fl.leaf[i];
      ra_part(&pl->ret, l->flt ? RA_F : RA_A, l->flt ? next_f++ : RISCV_A0,
              0, l->off, l->width, l->sign);
    }
    pl->uses_f = 1;
    return;
  }
  if (!rv_type_is_aggregate(t)) {
    int width = ra_scalar(c, t, &sign);
    if (width > c->w) {
      ra_part(&pl->ret, RA_A, RISCV_A0, 0, 0, c->w, 1);
      ra_part(&pl->ret, RA_A, RISCV_A1, 0, c->w, c->w, 1);
    } else {
      ra_part(&pl->ret, RA_A, RISCV_A0, 0, 0, width, sign);
    }
    return;
  }
  if (riscv_return_in_memory(c->abi, pl->ret_size)) {
    pl->sret = 1;
    return;
  }
  ra_part(&pl->ret, RA_A, RISCV_A0, 0, 0, c->w, 1);
  if (pl->ret_size > c->w) {
    ra_part(&pl->ret, RA_A, RISCV_A1, 0, c->w, c->w, 1);
  }
}

static int ra_plan(RaConv *c, const RaSig *sig, RaPlan *pl) {
  RiscvArgState st;
  int next_f = 0;
  int k;
  memset(pl, 0, sizeof(*pl));
  if (sig->count > RA_MAX) {
    return 0;
  }
  ra_place_ret(c, sig->ret, pl);
  riscv_arg_state_init(&st, c->abi);
  if (pl->sret) {
    st.next_reg = 1;
  }
  pl->count = sig->count;
  for (k = 0; k < sig->count; k++) {
    const MtlcType *t = sig->params[k];
    if (!t || !ra_place_arg(c, &st, &next_f, t, k >= sig->fixed, &pl->arg[k],
                            &pl->uses_f)) {
      return 0;
    }
    pl->size[k] = rv_type_is_aggregate(t) ? rv_type_size(t, c->w) : c->w;
  }
  pl->stack = ra_round(st.stack_cursor, 16);
  return 1;
}

static const char *ra_load(int w, int bytes, int sign) {
  switch (bytes) {
  case 1:
    return sign ? "lb" : "lbu";
  case 2:
    return sign ? "lh" : "lhu";
  case 4:
    return w == 8 && !sign ? "lwu" : "lw";
  default:
    return "ld";
  }
}

static const char *ra_store(int bytes) {
  switch (bytes) {
  case 1:
    return "sb";
  case 2:
    return "sh";
  case 4:
    return "sw";
  default:
    return "sd";
  }
}

static const char *ra_word_load(const RaText *t) {
  return t->w == 8 ? "ld" : "lw";
}

static const char *ra_word_store(const RaText *t) {
  return t->w == 8 ? "sd" : "sw";
}

static void ra_store_reg(RaText *t, const RaPart *p, int at) {
  if (p->where == RA_F) {
    ra_put(t, "%s fa%d, %d(sp)\n", p->bytes == 4 ? "fsw" : "fsd", p->reg,
           at);
  } else {
    ra_put(t, "%s %s, %d(sp)\n", ra_store(p->bytes), riscv_reg_name(p->reg),
           at);
  }
}

static void ra_load_reg(RaText *t, const RaPart *p, int at) {
  if (p->where == RA_F) {
    ra_put(t, "%s fa%d, %d(sp)\n", p->bytes == 4 ? "flw" : "fld", p->reg,
           at);
  } else {
    ra_put(t, "%s %s, %d(sp)\n", ra_load(t->w, p->bytes, p->sign),
           riscv_reg_name(p->reg), at);
  }
}

static void ra_copy(RaText *t, const char *from, int from_off,
                    const char *to, int to_off, int size) {
  int unit = size % 4 == 0 ? 4 : 1;
  int i;
  for (i = 0; i < size; i += unit) {
    ra_put(t, "%s t0, %d(%s)\n", unit == 4 ? "lw" : "lbu", from_off + i,
           from);
    ra_put(t, "%s t0, %d(%s)\n", unit == 4 ? "sw" : "sb", to_off + i, to);
  }
}

static void ra_pointer_into(RaText *t, const RaPart *p, int frame,
                            const char *rd) {
  if (p->where == RA_A) {
    ra_put(t, "mv %s, %s\n", rd, riscv_reg_name(p->reg));
  } else {
    ra_put(t, "%s %s, %d(sp)\n", ra_word_load(t), rd, frame + p->off);
  }
}

static void ra_copy_in(RaText *t, const RaLoc *src, const RaLoc *dst,
                       int size, int img, int frame) {
  int i;
  if (src->by_ref) {
    ra_pointer_into(t, &src->part[0], frame, "t1");
    if (dst->by_ref) {
      ra_put(t, "%s t1, %d(sp)\n", ra_word_store(t), img);
    } else {
      ra_copy(t, "t1", 0, "sp", img, size);
    }
    return;
  }
  for (i = 0; i < src->count; i++) {
    const RaPart *p = &src->part[i];
    if (p->where == RA_STACK) {
      ra_put(t, "%s t0, %d(sp)\n", ra_word_load(t), frame + p->off);
      ra_put(t, "%s t0, %d(sp)\n", ra_word_store(t), img + p->img);
    } else {
      ra_store_reg(t, p, img + p->img);
    }
  }
}

static void ra_copy_out(RaText *t, const RaLoc *src, const RaLoc *dst,
                        int img) {
  int i;
  if (dst->by_ref) {
    const RaPart *p = &dst->part[0];
    const char *rd = p->where == RA_A ? riscv_reg_name(p->reg) : "t0";
    if (src->by_ref) {
      ra_put(t, "%s %s, %d(sp)\n", ra_word_load(t), rd, img);
    } else {
      ra_put(t, "addi %s, sp, %d\n", rd, img);
    }
    if (p->where == RA_STACK) {
      ra_put(t, "%s t0, %d(sp)\n", ra_word_store(t), p->off);
    }
    return;
  }
  for (i = 0; i < dst->count; i++) {
    const RaPart *p = &dst->part[i];
    if (p->where == RA_STACK) {
      ra_put(t, "%s t0, %d(sp)\n", ra_load(t->w, p->bytes, p->sign),
             img + p->img);
      ra_put(t, "%s t0, %d(sp)\n", ra_word_store(t), p->off);
    } else {
      ra_load_reg(t, p, img + p->img);
    }
  }
}

typedef struct {
  int img[RA_MAX];
  int ret;
  int sret_slot;
  int fs_save;
  int ra_slot;
  int frame;
} RaFrame;

static int ra_frame(const RaPlan *in, const RaPlan *out, int save_fs,
                    RaFrame *f) {
  int at = out->stack;
  int k;
  for (k = 0; k < in->count; k++) {
    int size = in->size[k] > 16 ? in->size[k] : 16;
    f->img[k] = at;
    at += ra_round(size, 16);
  }
  f->ret = at;
  at += ra_round(in->ret_size > 16 ? in->ret_size : 16, 16);
  f->sret_slot = at;
  at += 8;
  f->fs_save = at;
  at += save_fs ? 12 * 8 : 0;
  f->ra_slot = at;
  at += 8;
  f->frame = ra_round(at, 16);
  return f->frame + in->stack <= 2032;
}

static void ra_save_fs(RaText *t, const RaFrame *f, int save, int store) {
  int i;
  if (!save) {
    return;
  }
  for (i = 0; i < 12; i++) {
    ra_put(t, "%s fs%d, %d(sp)\n", store ? "fsd" : "fld", i,
           f->fs_save + 8 * i);
  }
}

static void ra_return(RaText *t, const RaPlan *in, const RaPlan *out,
                      const RaFrame *f) {
  int i;
  if (!out->sret) {
    for (i = 0; i < out->ret.count; i++) {
      ra_store_reg(t, &out->ret.part[i], f->ret + out->ret.part[i].img);
    }
  }
  if (in->sret) {
    if (!out->sret) {
      ra_put(t, "%s t1, %d(sp)\n", ra_word_load(t), f->sret_slot);
      ra_copy(t, "sp", f->ret, "t1", 0, in->ret_size);
    }
    return;
  }
  for (i = 0; i < in->ret.count; i++) {
    ra_load_reg(t, &in->ret.part[i], f->ret + in->ret.part[i].img);
  }
}

static int ra_emit(RaText *t, const RaPlan *in, const RaPlan *out,
                   const char *target, int save_fs) {
  RaFrame f;
  int k;
  memset(&f, 0, sizeof(f));
  if (!ra_frame(in, out, save_fs, &f)) {
    return 0;
  }
  ra_put(t, "addi sp, sp, -%d\n", f.frame);
  ra_put(t, "%s ra, %d(sp)\n", ra_word_store(t), f.ra_slot);
  ra_save_fs(t, &f, save_fs, 1);
  if (in->sret) {
    ra_put(t, "%s a0, %d(sp)\n", ra_word_store(t), f.sret_slot);
  }
  for (k = 0; k < in->count; k++) {
    ra_copy_in(t, &in->arg[k], &out->arg[k], in->size[k], f.img[k],
               f.frame);
  }
  if (out->sret) {
    if (in->sret) {
      ra_put(t, "%s a0, %d(sp)\n", ra_word_load(t), f.sret_slot);
    } else {
      ra_put(t, "addi a0, sp, %d\n", f.ret);
    }
  }
  for (k = 0; k < in->count; k++) {
    ra_copy_out(t, &in->arg[k], &out->arg[k], f.img[k]);
  }
  ra_put(t, "call %s\n", target);
  ra_return(t, in, out, &f);
  ra_save_fs(t, &f, save_fs, 0);
  ra_put(t, "%s ra, %d(sp)\n", ra_word_load(t), f.ra_slot);
  ra_put(t, "addi sp, sp, %d\n", f.frame);
  ra_put(t, "ret\n");
  return t->ok;
}

typedef struct {
  IRProgram *prog;
  RaConv soft;
  RaConv hard;
  int save_fs;
  char **from;
  char **to;
  size_t count;
  size_t cap;
  char *error;
  size_t error_capacity;
  int failed;
} RaPass;

static int ra_fail(RaPass *ps, const char *fmt, const char *name) {
  if (!ps->failed && ps->error && ps->error_capacity) {
    snprintf(ps->error, ps->error_capacity, fmt, name);
  }
  ps->failed = 1;
  return 0;
}

static IRFunction *ra_function(IRProgram *prog, const char *name) {
  size_t i;
  for (i = 0; name && i < prog->function_count; i++) {
    if (prog->functions[i]->name &&
        strcmp(prog->functions[i]->name, name) == 0) {
      return prog->functions[i];
    }
  }
  return NULL;
}

static int ra_signature(const IRModuleSymbol *s, RaSig *sig) {
  sig->ret = s->return_type;
  sig->params = (const MtlcType *const *)s->param_types;
  sig->count = (int)s->param_count;
  sig->fixed = sig->count;
  return s->param_count == 0 || s->param_types != NULL;
}

static int ra_needs(RaPass *ps, const IRModuleSymbol *s, RaPlan *soft,
                    RaPlan *hard) {
  RaSig sig;
  if (!ra_signature(s, &sig)) {
    return 0;
  }
  if (!ra_plan(&ps->hard, &sig, hard)) {
    return -1;
  }
  if (!hard->uses_f) {
    return 0;
  }
  return ra_plan(&ps->soft, &sig, soft) ? 1 : -1;
}

static int ra_add_name(RaPass *ps, const char *from, const char *to) {
  if (ps->count == ps->cap) {
    size_t cap = ps->cap * 2 + 16;
    char **a = realloc(ps->from, cap * sizeof(*a));
    char **b = a ? realloc(ps->to, cap * sizeof(*b)) : NULL;
    if (a) {
      ps->from = a;
    }
    if (!b) {
      return 0;
    }
    ps->to = b;
    ps->cap = cap;
  }
  ps->from[ps->count] = strdup(from);
  ps->to[ps->count] = strdup(to);
  if (!ps->from[ps->count] || !ps->to[ps->count]) {
    return 0;
  }
  ps->count++;
  return 1;
}

static const char *ra_mapped(const RaPass *ps, const char *name) {
  size_t i;
  for (i = 0; name && i < ps->count; i++) {
    if (strcmp(ps->from[i], name) == 0) {
      return ps->to[i];
    }
  }
  return NULL;
}

static int ra_add_naked(RaPass *ps, const char *name, const char *text,
                        const IRModuleSymbol *like, SourceLocation where) {
  IRFunction *fn = ir_function_create(name);
  IRInstruction in;
  IRModuleSymbol entry;
  if (!fn) {
    return 0;
  }
  fn->is_naked = 1;
  fn->is_exported = like->is_exported;
  fn->location = where;
  memset(&in, 0, sizeof(in));
  in.op = IR_OP_INLINE_ASM;
  in.text = (char *)text;
  in.location = where;
  if (!ir_function_append_instruction(fn, &in)) {
    ir_function_destroy(fn);
    return 0;
  }
  memset(&in, 0, sizeof(in));
  in.op = IR_OP_RETURN;
  in.location = where;
  if (!ir_function_append_instruction(fn, &in) ||
      !ir_program_add_function(ps->prog, fn)) {
    ir_function_destroy(fn);
    return 0;
  }
  if (ir_program_lookup_symbol(ps->prog, name)) {
    return 1;
  }
  entry = *like;
  entry.name = (char *)name;
  entry.is_extern = 0;
  entry.has_body = 1;
  entry.link_name = NULL;
  return ir_program_add_symbol(ps->prog, &entry) != NULL;
}

static int ra_public(const IRProgram *prog, const IRFunction *fn,
                     const IRModuleSymbol *s);

static int ra_body_target(const IRProgram *prog, const IRModuleSymbol *s) {
  const char *link = s->link_name && s->link_name[0] ? s->link_name : NULL;
  IRFunction *fn = link ? ra_function((IRProgram *)prog, link) : NULL;
  const IRModuleSymbol *body =
      fn ? ir_program_lookup_symbol(prog, fn->name) : NULL;
  return fn && !fn->is_naked && !fn->is_interrupt &&
         !(body && ra_public(prog, fn, body));
}

static int ra_foreign(const IRProgram *prog, const IRModuleSymbol *s) {
  const char *link = s->link_name && s->link_name[0] ? s->link_name : s->name;
  return strncmp(s->name, "__mtl", 5) != 0 &&
         strncmp(s->name, "__mettle", 8) != 0 &&
         strncmp(link, "__mettle", 8) != 0 && !ra_body_target(prog, s);
}

static int ra_build(RaPass *ps, const RaPlan *in, const RaPlan *out,
                    const char *target, const char *name,
                    const IRModuleSymbol *like, SourceLocation where,
                    int save_fs) {
  RaText t;
  memset(&t, 0, sizeof(t));
  t.ok = 1;
  t.w = ps->soft.w;
  if (!ra_emit(&t, in, out, target, save_fs) ||
      !ra_add_naked(ps, name, t.text, like, where)) {
    free(t.text);
    return ra_fail(ps, "cannot build the calling-convention adapter for "
                       "'%s': its arguments do not fit one frame",
                   like->name);
  }
  return 1;
}

static int ra_float_pointer(const MtlcType *t) {
  size_t i;
  if (!t || t->kind != MTLC_TYPE_FUNCTION_POINTER) {
    return 0;
  }
  if (mtlc_type_is_float(t->fn_return_type)) {
    return 1;
  }
  for (i = 0; i < t->fn_param_count; i++) {
    if (t->fn_param_types && mtlc_type_is_float(t->fn_param_types[i])) {
      return 1;
    }
  }
  return 0;
}

static int ra_is_local(const IRFunction *fn, const char *name);

static int ra_names_symbol(const IRFunction *fn, const IRInstruction *in,
                           const char *name) {
  size_t a;
  const IROperand *ops[3];
  size_t i;
  ops[0] = &in->dest;
  ops[1] = &in->lhs;
  ops[2] = &in->rhs;
  for (i = 0; i < 3; i++) {
    if (ops[i]->kind == IR_OPERAND_SYMBOL && ops[i]->name &&
        strcmp(ops[i]->name, name) == 0 && !ra_is_local(fn, name)) {
      return 1;
    }
  }
  for (a = 0; a < in->argument_count; a++) {
    const IROperand *op = &in->arguments[a];
    if (op->kind == IR_OPERAND_SYMBOL && op->name &&
        strcmp(op->name, name) == 0 && !ra_is_local(fn, name)) {
      return 1;
    }
  }
  return 0;
}

static const MtlcType *ra_variadic_type(const IRInstruction *in, size_t k) {
  if (in->argument_types && in->argument_types[k]) {
    return in->argument_types[k];
  }
  if (in->arguments[k].kind == IR_OPERAND_STRING) {
    return mtlc_type_pointer(mtlc_type_scalar(MTLC_TYPE_INT8));
  }
  return NULL;
}

static int ra_variadic_call(RaPass *ps, IRInstruction *in,
                            const IRModuleSymbol *s, size_t serial) {
  const MtlcType *params[RA_MAX];
  RaSig sig;
  RaPlan soft;
  RaPlan hard;
  char name[512];
  size_t k;
  if (in->argument_count > RA_MAX) {
    return ra_fail(ps, "a call to the C variadic function '%s' passes more "
                       "than 24 arguments under a hardware floating-point "
                       "ABI",
                   s->name);
  }
  for (k = 0; k < in->argument_count; k++) {
    params[k] = k < s->param_count ? s->param_types[k]
                                   : ra_variadic_type(in, k);
    if (!params[k]) {
      return ra_fail(ps, "a variadic argument in a call to '%s' has no "
                         "known type, so its hardware floating-point "
                         "convention cannot be chosen",
                     s->name);
    }
  }
  sig.ret = s->return_type;
  sig.params = params;
  sig.count = (int)in->argument_count;
  sig.fixed = (int)s->param_count;
  if (!ra_plan(&ps->hard, &sig, &hard) || !ra_plan(&ps->soft, &sig, &soft)) {
    return ra_fail(ps, "a call to the C variadic function '%s' passes a "
                       "value the hardware floating-point calling "
                       "convention cannot pass here",
                   s->name);
  }
  snprintf(name, sizeof(name), "__mettle_abi_out_%s_%lu", s->name,
           (unsigned long)serial);
  if (!ra_build(ps, &soft, &hard, s->name, name, s, in->location,
                ps->save_fs)) {
    return 0;
  }
  in->text = (char *)string_intern(name);
  return in->text != NULL;
}

static int ra_variadic_calls(RaPass *ps, const IRModuleSymbol *s) {
  size_t functions = ps->prog->function_count;
  size_t serial = 0;
  size_t i;
  size_t k;
  if (s->param_count && !s->param_types) {
    return ra_fail(ps, "'%s' has no parameter types to adapt", s->name);
  }
  if (rv_type_is_aggregate(s->return_type)) {
    return ra_fail(ps, "'%s' is a C variadic function that returns an "
                       "aggregate; Mettle does not call one under a "
                       "hardware floating-point ABI",
                   s->name);
  }
  for (i = 0; i < ps->prog->module_symbol_count; i++) {
    const IRModuleSymbol *g = &ps->prog->module_symbols[i];
    for (k = 0; k < g->init_reloc_count; k++) {
      if (g->init_relocs[k].symbol &&
          strcmp(g->init_relocs[k].symbol, s->name) == 0) {
        return ra_fail(ps, "'%s' is a C variadic function with floating "
                           "point in its fixed part or result; under a "
                           "hardware floating-point ABI Mettle calls one "
                           "only by name, never through a pointer",
                       s->name);
      }
    }
    if (g->init_symbol_ref && strcmp(g->init_symbol_ref, s->name) == 0) {
      return ra_fail(ps, "'%s' is a C variadic function with floating "
                         "point in its fixed part or result; under a "
                         "hardware floating-point ABI Mettle calls one "
                         "only by name, never through a pointer",
                     s->name);
    }
  }
  for (i = 0; i < functions; i++) {
    IRFunction *fn = ps->prog->functions[i];
    for (k = 0; k < fn->instruction_count; k++) {
      IRInstruction *in = &fn->instructions[k];
      if (ra_names_symbol(fn, in, s->name)) {
        return ra_fail(ps, "'%s' is a C variadic function with floating "
                           "point in its fixed part or result; under a "
                           "hardware floating-point ABI Mettle calls one "
                           "only by name, never through a pointer",
                       s->name);
      }
      if (in->op == IR_OP_CALL && in->text &&
          strcmp(in->text, s->name) == 0 &&
          !ra_variadic_call(ps, in, s, serial++)) {
        return 0;
      }
    }
  }
  return 1;
}

static int ra_outgoing(RaPass *ps, const IRModuleSymbol *s,
                       SourceLocation where) {
  RaPlan soft;
  RaPlan hard;
  IRModuleSymbol like = *s;
  char name[512];
  size_t i;
  int need;
  for (i = 0; i < s->param_count; i++) {
    if (s->param_types && ra_float_pointer(s->param_types[i])) {
      return ra_fail(ps, "'%s' takes a pointer to a function with floating "
                         "point in its signature; under a hardware "
                         "floating-point ABI Mettle does not pass one to "
                         "foreign code yet",
                     s->name);
    }
  }
  need = ra_needs(ps, s, &soft, &hard);
  if (need < 0) {
    return ra_fail(ps, "'%s' has a parameter or result the hardware "
                       "floating-point calling convention cannot pass here "
                       "(float16, or more than 24 parameters)",
                   s->name);
  }
  if (need == 0) {
    return 1;
  }
  if (s->is_c_variadic) {
    return ra_variadic_calls(ps, s);
  }
  snprintf(name, sizeof(name), "__mettle_abi_out_%s", s->name);
  if (!ra_add_name(ps, s->name, name)) {
    return ra_fail(ps, "out of memory adapting '%s'", s->name);
  }
  return ra_build(ps, &soft, &hard, like.name, name, &like, where,
                  ps->save_fs);
}

static int ra_incoming(RaPass *ps, IRFunction *fn, const IRModuleSymbol *s) {
  RaPlan soft;
  RaPlan hard;
  IRModuleSymbol like = *s;
  IRModuleSymbol body;
  char name[512];
  char *renamed;
  char *old;
  int ok;
  int need = ra_needs(ps, s, &soft, &hard);
  if (need <= 0) {
    return 1;
  }
  snprintf(name, sizeof(name), "__mettle_abi_soft_%s", s->name);
  renamed = (char *)string_intern(name);
  if (!renamed || !ra_add_name(ps, s->name, name)) {
    return ra_fail(ps, "out of memory adapting '%s'", s->name);
  }
  body = like;
  body.name = renamed;
  body.is_exported = 0;
  if (!ir_program_add_symbol(ps->prog, &body)) {
    return ra_fail(ps, "out of memory adapting '%s'", like.name);
  }
  old = fn->name;
  like.name = old;
  like.is_exported = like.is_exported || fn->is_exported;
  fn->name = mettle_strdup(renamed);
  fn->is_exported = 0;
  ok = fn->name && ra_build(ps, &hard, &soft, renamed, old, &like,
                            fn->location, 0);
  free(old);
  return ok;
}

static int ra_ident(int c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '$';
}

static int ra_in_text(const char *text, const char *name) {
  size_t n = strlen(name);
  const char *at = text;
  while (n && (at = strstr(at, name)) != NULL) {
    int before = at == text || !ra_ident((unsigned char)at[-1]);
    if (before && !ra_ident((unsigned char)at[n])) {
      return 1;
    }
    at += n;
  }
  return 0;
}

static int ra_named_in_asm(const IRProgram *prog, const char *name) {
  size_t i;
  size_t k;
  for (i = 0; i < prog->function_count; i++) {
    const IRFunction *fn = prog->functions[i];
    for (k = 0; k < fn->instruction_count; k++) {
      const IRInstruction *in = &fn->instructions[k];
      if (in->op == IR_OP_INLINE_ASM && in->text &&
          ra_in_text(in->text, name)) {
        return 1;
      }
    }
  }
  return 0;
}

static void ra_rename(const RaPass *ps, char **name) {
  const char *to = ra_mapped(ps, *name);
  if (to) {
    *name = (char *)string_intern(to);
  }
}

static int ra_is_local(const IRFunction *fn, const char *name) {
  size_t i;
  for (i = 0; i < fn->parameter_count; i++) {
    if (fn->parameter_names[i] && strcmp(fn->parameter_names[i], name) == 0) {
      return 1;
    }
  }
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL && in->dest.kind == IR_OPERAND_SYMBOL &&
        in->dest.name && strcmp(in->dest.name, name) == 0) {
      return 1;
    }
  }
  return 0;
}

static void ra_rename_operand(const RaPass *ps, const IRFunction *fn,
                              IROperand *op) {
  if (op->kind == IR_OPERAND_SYMBOL && op->name &&
      ra_mapped(ps, op->name) && !ra_is_local(fn, op->name)) {
    ra_rename(ps, &op->name);
  }
}

static void ra_rewrite(const RaPass *ps, IRProgram *prog, size_t functions) {
  size_t i;
  size_t k;
  size_t a;
  for (i = 0; i < functions; i++) {
    IRFunction *fn = prog->functions[i];
    for (k = 0; k < fn->instruction_count; k++) {
      IRInstruction *in = &fn->instructions[k];
      if (in->op == IR_OP_CALL && in->text) {
        ra_rename(ps, &in->text);
      }
      ra_rename_operand(ps, fn, &in->dest);
      ra_rename_operand(ps, fn, &in->lhs);
      ra_rename_operand(ps, fn, &in->rhs);
      for (a = 0; a < in->argument_count; a++) {
        ra_rename_operand(ps, fn, &in->arguments[a]);
      }
    }
  }
  for (i = 0; i < prog->module_symbol_count; i++) {
    IRModuleSymbol *g = &prog->module_symbols[i];
    if (g->init_symbol_ref) {
      ra_rename(ps, &g->init_symbol_ref);
    }
    for (k = 0; k < g->init_reloc_count; k++) {
      ra_rename(ps, &g->init_relocs[k].symbol);
    }
  }
}

static SourceLocation ra_somewhere(const IRProgram *prog) {
  SourceLocation none;
  memset(&none, 0, sizeof(none));
  return prog->function_count ? prog->functions[0]->location : none;
}

static SourceLocation ra_caller(const IRProgram *prog, const char *name) {
  size_t i;
  size_t k;
  for (i = 0; i < prog->function_count; i++) {
    const IRFunction *fn = prog->functions[i];
    for (k = 0; fn && k < fn->instruction_count; k++) {
      const IRInstruction *in = &fn->instructions[k];
      if (in->op == IR_OP_CALL && in->text && strcmp(in->text, name) == 0) {
        return fn->location;
      }
    }
  }
  return ra_somewhere(prog);
}

static int ra_outgoing_all(RaPass *ps, size_t symbols) {
  size_t i;
  for (i = 0; i < symbols && !ps->failed; i++) {
    IRModuleSymbol s = ps->prog->module_symbols[i];
    IRFunction *fn;
    if (s.kind != IR_MODSYM_FUNCTION || !s.name) {
      continue;
    }
    fn = ra_function(ps->prog, s.name);
    if (fn ? fn->is_naked
           : s.is_extern && !s.has_body && ra_foreign(ps->prog, &s)) {
      (void)ra_outgoing(ps, &s, ra_caller(ps->prog, s.name));
    }
  }
  return !ps->failed;
}

static int ra_public(const IRProgram *prog, const IRFunction *fn,
                     const IRModuleSymbol *s) {
  return fn->is_exported || s->is_exported ||
         ra_named_in_asm(prog, fn->name);
}

static int ra_incoming_all(RaPass *ps, size_t functions) {
  size_t i;
  for (i = 0; i < functions && !ps->failed; i++) {
    IRFunction *fn = ps->prog->functions[i];
    const IRModuleSymbol *s;
    if (fn->is_naked || fn->is_interrupt || !fn->name) {
      continue;
    }
    s = ir_program_lookup_symbol(ps->prog, fn->name);
    if (s && s->kind == IR_MODSYM_FUNCTION && ra_public(ps->prog, fn, s)) {
      (void)ra_incoming(ps, fn, s);
    }
  }
  return !ps->failed;
}

int riscv_abi_adapt(IRProgram *prog, int xlen, uint64_t extensions,
                    unsigned flen, char *error, size_t error_capacity) {
  RaPass ps;
  size_t functions = prog->function_count;
  size_t symbols = prog->module_symbol_count;
  size_t i;
  int ok;
  memset(&ps, 0, sizeof(ps));
  ps.prog = prog;
  ps.soft.abi = riscv_abi_isa(xlen, extensions);
  ps.soft.w = xlen / 8;
  ps.soft.flen = 0;
  ps.hard = ps.soft;
  ps.hard.flen = (int)flen;
  ps.save_fs = flen == 32 && (extensions & RISCV_EXT_D);
  ps.error = error;
  ps.error_capacity = error_capacity;
  ok = ra_outgoing_all(&ps, symbols) && ra_incoming_all(&ps, functions);
  if (ok) {
    ra_rewrite(&ps, prog, functions);
  }
  for (i = 0; i < ps.count; i++) {
    free(ps.from[i]);
    free(ps.to[i]);
  }
  free(ps.from);
  free(ps.to);
  return ok;
}
