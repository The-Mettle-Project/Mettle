#include "codegen/binary/riscv_ir_internal.h"

#include <stdlib.h>
#include <string.h>

#define RV_LIVE_LIMIT ((size_t)1 << 22)
#define RV_SHARED_LIMIT 4096

static const int rv_home_regs[RV_HOME_REGS] = {
    RISCV_S1, RISCV_S2, RISCV_S3, RISCV_S4,  RISCV_S5, RISCV_S6,
    RISCV_S7, RISCV_S8, RISCV_S9, RISCV_S10, RISCV_S11};

int rv_home_reg(int index) { return rv_home_regs[index]; }

int rv_homes_disabled(void) {
  const char *value = getenv("METTLE_RISCV_NO_HOMES");
  return value && value[0] && strcmp(value, "0") != 0;
}

static int rv_known_op(IROpcode op) {
  switch (op) {
  case IR_OP_NOP:
  case IR_OP_PREFETCH:
  case IR_OP_DECLARE_LOCAL:
  case IR_OP_LABEL:
  case IR_OP_JUMP:
  case IR_OP_BRANCH_ZERO:
  case IR_OP_BRANCH_EQ:
  case IR_OP_RETURN:
  case IR_OP_ASSIGN:
  case IR_OP_ADDRESS_OF:
  case IR_OP_LOAD:
  case IR_OP_STORE:
  case IR_OP_BINARY:
  case IR_OP_UNARY:
  case IR_OP_CAST:
  case IR_OP_SELECT:
  case IR_OP_MEMCPY_INLINE:
  case IR_OP_CALL:
  case IR_OP_CALL_INDIRECT:
    return 1;
  default:
    return 0;
  }
}

static int rv_function_eligible(const RvFunc *f) {
  const IRFunction *fn = f->fn;
  size_t i;
  if (f->p->no_homes || fn->is_interrupt || fn->is_naked) {
    return 0;
  }
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (!rv_known_op(in->op) ||
        (in->is_volatile && in->op != IR_OP_LOAD && in->op != IR_OP_STORE)) {
      return 0;
    }
  }
  for (i = 0; i < f->value_count; i++) {
    const RvValue *v = &f->values[i];
    if (v->kind == RV_VAL_GLOBAL && v->symbol && v->symbol->is_volatile) {
      return 0;
    }
  }
  return 1;
}

static int rv_shape_key(const RvFunc *f, const MtlcType *t) {
  int is_unsigned = 0;
  int width;
  if (!t) {
    return -1;
  }
  if (rv_type_is_aggregate(t) || rv_type_is_float(t)) {
    return -2;
  }
  width = rv_scalar_width(t, f->p->word, &is_unsigned);
  return width * 2 + is_unsigned;
}

static void rv_exclude(RvFunc *f, const IROperand *op, char *excluded) {
  int index;
  if ((op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL) &&
      op->name && rv_map_get(&f->names, op->name, &index)) {
    excluded[index] = 1;
  }
}

static void rv_check_declaration(RvFunc *f, const IRInstruction *in,
                                 char *excluded) {
  const MtlcType *t =
      in->value_type ? in->value_type : rv_lookup_type(f->p, in->text);
  RvValue *v = in->dest.kind == IR_OPERAND_SYMBOL ? rv_value(f, in->dest.name)
                                                  : NULL;
  if (v && v->kind == RV_VAL_LOCAL &&
      rv_shape_key(f, t) != rv_shape_key(f, v->type)) {
    excluded[v - f->values] = 1;
  }
}

static int rv_mark_exclusions(RvFunc *f, char *excluded) {
  size_t i;
  for (i = 0; i < f->fn->instruction_count; i++) {
    const IRInstruction *in = &f->fn->instructions[i];
    if (in->op == IR_OP_ADDRESS_OF) {
      rv_exclude(f, &in->lhs, excluded);
    } else if (in->op == IR_OP_DECLARE_LOCAL) {
      rv_check_declaration(f, in, excluded);
    } else if ((in->op == IR_OP_CALL || in->op == IR_OP_CALL_INDIRECT) &&
               in->dest.kind != IR_OPERAND_NONE &&
               !rv_call_writes_dest(f, in)) {
      rv_exclude(f, &in->dest, excluded);
    }
  }
  return !riscv_emit_failed(f->e);
}

static int rv_value_candidate(const RvValue *v) {
  if (v->kind == RV_VAL_TEMP) {
    return 1;
  }
  if (v->kind != RV_VAL_LOCAL && v->kind != RV_VAL_PARAM) {
    return 0;
  }
  return v->type && !rv_type_is_aggregate(v->type) &&
         !rv_type_is_float(v->type);
}

static int rv_fused_temp(RvFunc *f, size_t i) {
  const IRInstruction *in = &f->fn->instructions[i];
  const IRInstruction *next;
  RvValue *v;
  if (i + 1 >= f->fn->instruction_count) {
    return -1;
  }
  next = in + 1;
  if (in->op != IR_OP_BINARY || in->is_float || !in->text ||
      in->dest.kind != IR_OPERAND_TEMP || !in->dest.name ||
      next->op != IR_OP_BRANCH_ZERO || next->lhs.kind != IR_OPERAND_TEMP ||
      !next->lhs.name || strcmp(in->dest.name, next->lhs.name) != 0) {
    return -1;
  }
  if (strcmp(in->text, "<") != 0 && strcmp(in->text, "<=") != 0 &&
      strcmp(in->text, ">") != 0 && strcmp(in->text, ">=") != 0 &&
      strcmp(in->text, "==") != 0 && strcmp(in->text, "!=") != 0) {
    return -1;
  }
  v = rv_value(f, in->dest.name);
  return v && v->uses == 2 ? (int)(v - f->values) : -1;
}

static int rv_pick_candidates(RvFunc *f, RvLive *L) {
  char *excluded = calloc(f->value_count + 1, 1);
  size_t i;
  int ok;
  L->cand_of = malloc((f->value_count + 1) * sizeof(int));
  L->cands = calloc(f->value_count + 1, sizeof(RvCand));
  if (!excluded || !L->cand_of || !L->cands) {
    free(excluded);
    return 0;
  }
  ok = rv_mark_exclusions(f, excluded);
  for (i = 0; i < f->value_count; i++) {
    RvCand *c = &L->cands[L->ncand];
    L->cand_of[i] = -1;
    if (excluded[i] || !rv_value_candidate(&f->values[i])) {
      continue;
    }
    L->cand_of[i] = L->ncand++;
    c->value = (int)i;
    c->param = f->values[i].kind == RV_VAL_PARAM;
    c->reg = -1;
    c->slot = -1;
  }
  for (i = 0; i < f->fn->instruction_count; i++) {
    int fused = rv_fused_temp(f, i);
    if (fused >= 0 && L->cand_of[fused] >= 0) {
      L->cands[L->cand_of[fused]].no_reg = 1;
    }
  }
  free(excluded);
  return ok;
}

static void rv_add_weight(RvLive *L, int c, unsigned long long w) {
  if (c >= 0) {
    L->cands[c].weight += w;
  }
}

static int rv_weigh(RvLive *L) {
  unsigned long long *w = rv_live_weights(L);
  int i;
  if (!w) {
    return 0;
  }
  for (i = 0; i < L->n; i++) {
    const IRInstruction *in = &L->f->fn->instructions[i];
    const IROperand *op;
    size_t k;
    for (k = 0; (op = rv_live_use_at(in, k)) != NULL; k++) {
      rv_add_weight(L, rv_live_cand(L, op), w[i]);
    }
    rv_add_weight(L, rv_live_def(L, in), w[i]);
  }
  free(w);
  return 1;
}

static int rv_range_busy(const unsigned long long *map, int lo, int hi) {
  int i = lo;
  while (i <= hi) {
    if ((i & 63) == 0 && i + 63 <= hi) {
      if (map[i >> 6]) {
        return 1;
      }
      i += 64;
    } else {
      if ((map[i >> 6] >> (i & 63)) & 1u) {
        return 1;
      }
      i++;
    }
  }
  return 0;
}

static void rv_range_take(unsigned long long *map, int lo, int hi) {
  int i;
  for (i = lo; i <= hi; i++) {
    map[i >> 6] |= 1ull << (i & 63);
  }
}

static int rv_fits(const RvLive *L, const RvCand *c,
                   const unsigned long long *map) {
  int s;
  for (s = c->first; s < c->first + c->count; s++) {
    if (rv_range_busy(map, L->spans[s].start, L->spans[s].end)) {
      return 0;
    }
  }
  return 1;
}

static void rv_take(const RvLive *L, const RvCand *c,
                    unsigned long long *map) {
  int s;
  for (s = c->first; s < c->first + c->count; s++) {
    rv_range_take(map, L->spans[s].start, L->spans[s].end);
  }
}

typedef struct {
  unsigned long long weight;
  int index;
} RvRank;

static int rv_by_weight(const void *a, const void *b) {
  const RvRank *x = (const RvRank *)a;
  const RvRank *y = (const RvRank *)b;
  if (x->weight != y->weight) {
    return x->weight > y->weight ? -1 : 1;
  }
  return x->index - y->index;
}

static int rv_units(const RvFunc *f) {
  return rv_split(f->p) ? RV_HOME_REGS / 2 : RV_HOME_REGS;
}

static int rv_assign_regs(RvLive *L, size_t map_words) {
  int units = rv_units(L->f);
  unsigned long long *maps = calloc((size_t)units * map_words, sizeof(*maps));
  RvRank *rank = malloc(((size_t)L->ncand + 1) * sizeof(*rank));
  int i;
  int u;
  if (!maps || !rank) {
    free(maps);
    free(rank);
    return 0;
  }
  for (i = 0; i < L->ncand; i++) {
    rank[i].weight = L->cands[i].weight;
    rank[i].index = i;
  }
  qsort(rank, (size_t)L->ncand, sizeof(*rank), rv_by_weight);
  for (i = 0; i < L->ncand; i++) {
    RvCand *c = &L->cands[rank[i].index];
    if (c->no_reg || c->weight == 0) {
      continue;
    }
    for (u = 0; u < units; u++) {
      unsigned long long *map = maps + (size_t)u * map_words;
      if (rv_fits(L, c, map)) {
        rv_take(L, c, map);
        c->reg = u;
        break;
      }
    }
  }
  free(maps);
  free(rank);
  return 1;
}

static int rv_share_slots(RvLive *L, size_t map_words, int *nslots) {
  unsigned long long *maps = NULL;
  int tracked = 0;
  int i;
  int s;
  *nslots = 0;
  for (i = 0; i < L->ncand; i++) {
    RvCand *c = &L->cands[i];
    if (c->reg >= 0) {
      continue;
    }
    for (s = 0; s < tracked; s++) {
      if (rv_fits(L, c, maps + (size_t)s * map_words)) {
        break;
      }
    }
    if (s == tracked && tracked < RV_SHARED_LIMIT) {
      unsigned long long *grown =
          realloc(maps, (size_t)(tracked + 1) * map_words * sizeof(*maps));
      if (!grown) {
        free(maps);
        return 0;
      }
      maps = grown;
      memset(maps + (size_t)tracked * map_words, 0,
             map_words * sizeof(*maps));
      tracked++;
    }
    if (s < tracked) {
      rv_take(L, c, maps + (size_t)s * map_words);
      c->slot = s;
    } else {
      c->slot = *nslots;
    }
    if (c->slot + 1 > *nslots) {
      *nslots = c->slot + 1;
    }
  }
  free(maps);
  return 1;
}

static void rv_set_homes(RvFunc *f, const RvLive *L) {
  int i;
  for (i = 0; i < L->ncand; i++) {
    const RvCand *c = &L->cands[i];
    RvValue *v = &f->values[c->value];
    if (c->reg < 0) {
      continue;
    }
    if (rv_split(f->p)) {
      v->home = rv_home_regs[2 * c->reg];
      v->home_hi = rv_home_regs[2 * c->reg + 1];
      f->saved |= 3u << (2 * c->reg);
    } else {
      v->home = rv_home_regs[c->reg];
      f->saved |= 1u << c->reg;
    }
  }
}

static int rv_saved_count(const RvFunc *f) {
  int count = 0;
  int i;
  for (i = 0; i < RV_HOME_REGS; i++) {
    count += (int)((f->saved >> i) & 1u);
  }
  return count;
}

static int rv_lay_out(RvFunc *f, const RvLive *L, int nslots) {
  int *offsets = calloc((size_t)nslots + 1, sizeof(*offsets));
  int count = rv_saved_count(f);
  size_t i;
  int s;
  if (!offsets) {
    return rv_fail(f, "out of memory laying out the frame");
  }
  if (count > 0) {
    f->save_area = rv_frame_alloc(f, count * f->p->word, f->p->word);
  }
  for (i = 0; i < f->value_count; i++) {
    if (L->cand_of[i] < 0) {
      rv_value_slot(f, &f->values[i]);
    }
  }
  for (s = 0; s < nslots; s++) {
    offsets[s] = rv_frame_alloc(f, RV_SLOT, RV_SLOT);
  }
  for (s = 0; s < L->ncand; s++) {
    const RvCand *c = &L->cands[s];
    if (c->reg < 0) {
      f->values[c->value].offset = offsets[c->slot];
      f->values[c->value].size = RV_SLOT;
    }
  }
  free(offsets);
  return !riscv_emit_failed(f->e);
}

static int rv_small_enough(const RvLive *L) {
  size_t words = ((size_t)L->ncand + 64) / 64 + 1;
  return (size_t)L->n * words <= RV_LIVE_LIMIT;
}

int rv_plan_homes(RvFunc *f) {
  RvLive L;
  size_t map_words;
  int nslots = 0;
  int ok;
  f->planned = 0;
  if (!rv_function_eligible(f)) {
    return 1;
  }
  memset(&L, 0, sizeof(L));
  L.f = f;
  L.n = (int)f->fn->instruction_count;
  map_words = ((size_t)L.n + 64) / 64 + 1;
  ok = rv_pick_candidates(f, &L);
  if (!ok && !riscv_emit_failed(f->e)) {
    rv_fail(f, "out of memory choosing registers");
  }
  if (ok && rv_small_enough(&L) && rv_live_build(&L) && rv_weigh(&L) &&
      rv_assign_regs(&L, map_words) &&
      rv_share_slots(&L, map_words, &nslots)) {
    rv_set_homes(f, &L);
    f->planned = 1;
    ok = rv_lay_out(f, &L, nslots);
  }
  rv_live_free(&L);
  return ok && !riscv_emit_failed(f->e);
}

int rv_save_homes(RvFunc *f, int restore) {
  int k = 0;
  int i;
  for (i = 0; i < RV_HOME_REGS; i++) {
    int at = f->save_area + k * f->p->word;
    int ok;
    if (!((f->saved >> i) & 1u)) {
      continue;
    }
    ok = restore ? riscv_emit_load(f->e, rv_word_load(f), rv_home_regs[i],
                                   RISCV_S0, at)
                 : riscv_emit_store(f->e, rv_word_store(f), rv_home_regs[i],
                                    RISCV_S0, at);
    if (!ok) {
      return 0;
    }
    k++;
  }
  return 1;
}
