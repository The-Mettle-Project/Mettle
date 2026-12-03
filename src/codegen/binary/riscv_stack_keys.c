#include "codegen/binary/riscv_stack.h"

#include <stdlib.h>
#include <string.h>

#define RS_ANY (-1)
#define RS_MAX_KEYS 64

typedef struct {
  RsKey keys[RS_MAX_KEYS];
  size_t count;
  size_t sites;
  int overflow;
  int forged;
} RsKeys;

static int rs_code(const MtlcType *t) {
  if (!t) {
    return RS_ANY;
  }
  if (t->kind == MTLC_TYPE_VOID) {
    return 0;
  }
  return 1 + (int)t->kind * 4096 + (int)(t->size & 4095);
}

static int rs_ret_code(const MtlcType *t) {
  if (!t) {
    return RS_ANY;
  }
  switch (t->kind) {
  case MTLC_TYPE_VOID:
    return 0;
  case MTLC_TYPE_FLOAT32:
    return 2;
  case MTLC_TYPE_FLOAT64:
    return 3;
  case MTLC_TYPE_FLOAT16:
    return 4;
  case MTLC_TYPE_BFLOAT16:
    return 5;
  case MTLC_TYPE_STRING:
    return 6;
  case MTLC_TYPE_STRUCT:
  case MTLC_TYPE_ARRAY:
  case MTLC_TYPE_TAGGED_ENUM:
    return 7;
  default:
    return 1;
  }
}

static int rs_aggregate(const MtlcType *t) {
  return t && (t->kind == MTLC_TYPE_STRUCT || t->kind == MTLC_TYPE_ARRAY ||
               t->kind == MTLC_TYPE_TAGGED_ENUM);
}

static void rs_key_of(RsKey *k, MtlcType *const *params, size_t count,
                      const MtlcType *ret) {
  size_t i;
  memset(k, 0, sizeof(*k));
  k->count = (int)count;
  k->ret = rs_ret_code(ret);
  for (i = 0; i < count && i < RS_MAX_ARGS; i++) {
    k->arg[i] = params ? rs_code(params[i]) : RS_ANY;
  }
}

static void rs_key_add(RsKeys *ks, const RsKey *k) {
  size_t i;
  for (i = 0; i < ks->count; i++) {
    if (memcmp(&ks->keys[i], k, sizeof(*k)) == 0) {
      return;
    }
  }
  if (ks->count < RS_MAX_KEYS) {
    ks->keys[ks->count++] = *k;
  } else {
    ks->overflow = 1;
  }
}

static void rs_site_key(const IRInstruction *in, RsKey *k) {
  size_t i;
  memset(k, 0, sizeof(*k));
  k->count = (int)in->argument_count;
  k->ret = rs_ret_code(in->value_type);
  for (i = 0; i < in->argument_count && i < RS_MAX_ARGS; i++) {
    k->arg[i] = RS_ANY;
  }
}

static int rs_same_code(int a, int b) {
  return a == RS_ANY || b == RS_ANY || a == b;
}

static int rs_args_match(const RsKey *site, const RsKey *fn, int skip) {
  int i;
  for (i = 0; i < fn->count && i < RS_MAX_ARGS && i + skip < RS_MAX_ARGS;
       i++) {
    if (!rs_same_code(site->arg[i + skip], fn->arg[i])) {
      return 0;
    }
  }
  return 1;
}

static int rs_match(const RsKey *site, const RsKey *fn, int aggregate_ret) {
  if (site->count == fn->count) {
    return rs_same_code(site->ret, fn->ret) && rs_args_match(site, fn, 0);
  }
  return aggregate_ret && site->count == fn->count + 1 &&
         rs_args_match(site, fn, 1);
}

static void rs_ir_keys(RsCtx *c, const IRFunction *start, RsKeys *ks,
                       unsigned char *known) {
  size_t *queue = calloc(c->p->fn_count + 1, sizeof(*queue));
  size_t head = 0;
  size_t tail = 0;
  const IRFunction *fn = start;
  if (!queue) {
    c->failed = 1;
    return;
  }
  c->stamp++;
  while (fn) {
    size_t i;
    for (i = 0; i < fn->instruction_count; i++) {
      const IRInstruction *in = &fn->instructions[i];
      RvFnInfo *callee;
      RsKey k;
      if (in->op == IR_OP_CALL_INDIRECT) {
        int got = rs_site_targets(c, fn, in, known);
        ks->sites++;
        if (got < 0) {
          ks->forged = 1;
        }
        if (got <= 0) {
          rs_site_key(in, &k);
          rs_key_add(ks, &k);
        }
      }
      callee = in->op == IR_OP_CALL && in->text ? rv_find_fn(c->p, in->text)
                                                : NULL;
      if (callee && callee->fn && c->seen[callee - c->p->fns] != c->stamp) {
        c->seen[callee - c->p->fns] = c->stamp;
        queue[tail++] = (size_t)(callee - c->p->fns);
      }
    }
    fn = head < tail ? c->p->fns[queue[head++]].fn : NULL;
  }
  free(queue);
}

static void rs_asm_keys(RsCtx *c, RsKeys *ks) {
  size_t i;
  size_t j;
  for (i = 0; i < c->fn_count; i++) {
    const IRModuleSymbol *s = c->fns[i].sym;
    if (!c->fns[i].ir || !c->fns[i].ir->is_naked || !s || !s->param_types) {
      continue;
    }
    for (j = 0; j < s->param_count; j++) {
      const MtlcType *t = s->param_types[j];
      RsKey k;
      if (t && t->kind == MTLC_TYPE_FUNCTION_POINTER) {
        rs_key_of(&k, t->fn_param_types, t->fn_param_count,
                  t->fn_return_type);
        rs_key_add(ks, &k);
      }
    }
  }
}

static int rs_process_main(const RsFn *f) {
  return riscv_ecall_linux() && f->name && strcmp(f->name, "main") == 0;
}

static int rs_fn_matches(const RsCtx *c, size_t fn, const RsKeys *ks) {
  const IRModuleSymbol *s = c->fns[fn].sym;
  RsKey k;
  size_t i;
  if (!s || ks->overflow || rs_process_main(&c->fns[fn])) {
    return 1;
  }
  rs_key_of(&k, s->param_types, s->param_count, s->return_type);
  for (i = 0; i < ks->count; i++) {
    if (rs_match(&ks->keys[i], &k, rs_aggregate(s->return_type))) {
      return 1;
    }
  }
  return 0;
}

static int rs_asm_target(const RsFn *f) { return !f->ir || f->ir->is_naked; }

static int rs_fits(RsCtx *c, size_t i, const RsKeys *ks,
                   const unsigned char *known) {
  if (!ks->count && !ks->sites) {
    return 1;
  }
  return known[i] || (ks->count && rs_fn_matches(c, i, ks));
}

void rs_candidates(RsCtx *c, size_t fn, int jump, size_t **out,
                   size_t *count) {
  RsKeys ks;
  size_t i;
  int from_asm = rs_asm_target(&c->fns[fn]);
  unsigned char *known = calloc(c->fn_count + 1, 1);
  memset(&ks, 0, sizeof(ks));
  *count = 0;
  *out = calloc(c->fn_count + 1, sizeof(**out));
  if (!*out || !known) {
    free(known);
    c->failed = 1;
    return;
  }
  if (!from_asm) {
    rs_ir_keys(c, c->fns[fn].ir, &ks, known);
  } else if (!jump) {
    rs_asm_keys(c, &ks);
  }
  for (i = 0; i < c->fn_count; i++) {
    const RsFn *f = &c->fns[i];
    int fits = from_asm && jump ? rs_asm_target(f)
                                : rs_fits(c, i, &ks, known);
    if (f->addr_taken && !f->interrupt && f->start < f->end && fits) {
      (*out)[(*count)++] = i;
    }
  }
  free(known);
}

static int rs_key_fits_any(RsCtx *c, const RsKey *k) {
  size_t i;
  for (i = 0; i < c->fn_count; i++) {
    const RsFn *f = &c->fns[i];
    const IRModuleSymbol *s = f->sym;
    RsKey own;
    if (!f->addr_taken || f->interrupt || f->start >= f->end) {
      continue;
    }
    if (!s || rs_process_main(f)) {
      return 1;
    }
    rs_key_of(&own, s->param_types, s->param_count, s->return_type);
    if (rs_match(k, &own, rs_aggregate(s->return_type))) {
      return 1;
    }
  }
  return 0;
}

int rs_open_sites(RsCtx *c, size_t fn) {
  RsKeys ks;
  size_t i;
  unsigned char *known;
  int open = 0;
  if (rs_asm_target(&c->fns[fn])) {
    return 0;
  }
  known = calloc(c->fn_count + 1, 1);
  if (!known) {
    c->failed = 1;
    return 0;
  }
  memset(&ks, 0, sizeof(ks));
  rs_ir_keys(c, c->fns[fn].ir, &ks, known);
  open = ks.forged ? 2 : 0;
  for (i = 0; i < ks.count && !ks.overflow && !open; i++) {
    open = !rs_key_fits_any(c, &ks.keys[i]);
  }
  free(known);
  return open;
}
