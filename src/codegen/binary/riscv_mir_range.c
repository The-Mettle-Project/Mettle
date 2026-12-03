#include "codegen/binary/riscv_mir_range.h"

#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RM_RANGE_U32 4294967295LL
#define RM_RANGE_I32 2147483647LL

int rm_range_spend(RmRangeCtx *c, int64_t units) {
  c->work += units;
  return c->work <= c->work_limit;
}

RmRange rm_range_type(RmSel *s, const MtlcType *type) {
  int is_unsigned = 0;
  int width;
  if (!type || rv_type_is_aggregate(type) || rv_type_is_float(type)) {
    return rm_range_full();
  }
  width = rv_scalar_width(type, s->word, &is_unsigned);
  return rm_range_width(width, is_unsigned);
}

static RmRange rm_range_of_upper(RmUpper u) {
  switch (u) {
  case RM_UPPER_ZERO_SIGN:
    return rm_range_make(0, RM_RANGE_I32);
  case RM_UPPER_ZERO:
    return rm_range_make(0, RM_RANGE_U32);
  case RM_UPPER_SIGN:
    return rm_range_make(-RM_RANGE_I32 - 1, RM_RANGE_I32);
  default:
    return rm_range_full();
  }
}

static RmRange rm_range_address(const RmSel *s) {
  return s->word == 4 ? rm_range_make(0, RM_RANGE_U32) : rm_range_full();
}

static RmRange rm_range_plain(RmSel *s, const IRInstruction *in) {
  RmUpper u = rm_upper_plain(s, in);
  return s->word != 4 && u == RM_UPPER_ZERO ? rm_range_full()
                                            : rm_range_of_upper(u);
}

static RmRange rm_range_symbol(RmSel *s, const RvValue *v) {
  switch (v->kind) {
  case RV_VAL_CONST:
    return rm_range_point(v->symbol ? v->symbol->const_value : 0);
  case RV_VAL_FUNC:
    return rm_range_address(s);
  case RV_VAL_TEMP:
    return rm_range_full();
  default:
    break;
  }
  if (rv_type_is_aggregate(v->type)) {
    return rv_type_size(v->type, s->word) > RV_SLOT ? rm_range_address(s)
                                                     : rm_range_full();
  }
  return rm_range_type(s, v->type);
}

static void rm_range_resolve(RmRangeCtx *c, const IROperand *op, int *value,
                             RmRange *fixed) {
  RmSel *s = c->s;
  RvValue *v;
  int idx;
  *value = RM_NONE;
  *fixed = rm_range_full();
  if (op->kind == IR_OPERAND_INT) {
    *fixed = rm_range_point(op->int_value);
    return;
  }
  if (op->kind == IR_OPERAND_STRING) {
    *fixed = rm_range_address(s);
    return;
  }
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name) {
    return;
  }
  v = rv_value(&s->f, op->name);
  if (!v) {
    return;
  }
  idx = (int)(v - s->f.values);
  if (s->home[idx] != RM_NONE) {
    *value = idx;
  } else {
    *fixed = rm_range_symbol(s, v);
  }
}

static unsigned char rm_range_operator(const IRInstruction *in) {
  static const struct {
    const char *text;
    unsigned char code;
  } table[] = {{"+", RM_RC_ADD},     {"-", RM_RC_SUB},   {"*", RM_RC_MUL},
               {"&", RM_RC_AND},     {"|", RM_RC_OR},    {"^", RM_RC_XOR},
               {"<<", RM_RC_SHL},    {">>", RM_RC_SHR},  {"/", RM_RC_DIV},
               {"%", RM_RC_REM},     {"<", RM_RC_LT},    {"<=", RM_RC_LE},
               {">", RM_RC_GT},      {">=", RM_RC_GE},   {"==", RM_RC_EQ},
               {"!=", RM_RC_NE},     {"&&", RM_RC_TRUTH},
               {"||", RM_RC_TRUTH}};
  const char *op = in->text;
  size_t k;
  if (in->is_float || !op) {
    return RM_RC_NONE;
  }
  if (in->op == IR_OP_UNARY) {
    if (strcmp(op, "-") == 0) {
      return RM_RC_NEG;
    }
    if (strcmp(op, "~") == 0) {
      return RM_RC_NOT;
    }
    return strcmp(op, "!") == 0 ? RM_RC_TRUTH : RM_RC_NONE;
  }
  for (k = 0; k < sizeof(table) / sizeof(table[0]); k++) {
    if (strcmp(op, table[k].text) == 0) {
      return table[k].code;
    }
  }
  return RM_RC_NONE;
}

static RmRange rm_range_cast_target(RmRangeCtx *c, const IRInstruction *in,
                                    unsigned char *code) {
  RmSel *s = c->s;
  const MtlcType *named = rv_lookup_type(s->p, in->text);
  const MtlcType *target = named ? named : in->value_type;
  const char *text = in->text ? in->text : "?";
  *code = RM_RC_NONE;
  if (in->is_float || rv_type_is_float(target)) {
    c->floats = 1;
    return rm_range_full();
  }
  if (target && target->kind == MTLC_TYPE_BOOL) {
    return rm_range_make(0, 1);
  }
  *code = RM_RC_CAST;
  if (strchr(text, '*')) {
    return rm_range_address(s);
  }
  if (!target) {
    *code = RM_RC_NONE;
    return rm_range_full();
  }
  return rm_range_type(s, target);
}

static RmRange rm_range_load(RmSel *s, const IRInstruction *in) {
  long long size = in->rhs.kind == IR_OPERAND_INT ? in->rhs.int_value : 8;
  if (size == 1 || size == 2 || size == 4) {
    return rm_range_width((int)size, in->is_unsigned != 0);
  }
  return rm_range_plain(s, in);
}

static RmRange rm_range_shape(RmSel *s, const IRInstruction *in,
                              int *width) {
  int is_unsigned = 0;
  *width = RV_SLOT;
  if (in->value_type && !rv_type_is_aggregate(in->value_type)) {
    *width = rv_scalar_width(in->value_type, s->word, &is_unsigned);
  }
  return rm_range_width(*width, is_unsigned);
}

static int rm_range_known(const IRInstruction *in) {
  size_t k;
  if (in->is_float || in->dest.kind == IR_OPERAND_FLOAT ||
      in->lhs.kind == IR_OPERAND_FLOAT || in->rhs.kind == IR_OPERAND_FLOAT) {
    return 0;
  }
  for (k = 0; k < in->argument_count; k++) {
    if (in->arguments[k].kind == IR_OPERAND_FLOAT ||
        in->arguments[k].kind == IR_OPERAND_LABEL) {
      return 0;
    }
  }
  switch (in->op) {
  case IR_OP_NOP:
  case IR_OP_PREFETCH:
  case IR_OP_DECLARE_LOCAL:
  case IR_OP_LABEL:
  case IR_OP_JUMP:
  case IR_OP_BRANCH_ZERO:
  case IR_OP_BRANCH_EQ:
  case IR_OP_RETURN:
    return 1;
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
    return in->dest.kind != IR_OPERAND_LABEL &&
           in->lhs.kind != IR_OPERAND_LABEL &&
           in->rhs.kind != IR_OPERAND_LABEL;
  default:
    return 0;
  }
}

static int rm_range_extras(const IRInstruction *in) {
  if (in->op == IR_OP_SELECT) {
    return in->argument_count >= 1 ? 1 : 0;
  }
  if (in->op == IR_OP_CALL || in->op == IR_OP_CALL_INDIRECT) {
    return (int)in->argument_count;
  }
  return in->op == IR_OP_STORE || in->op == IR_OP_MEMCPY_INLINE ? 1 : 0;
}

static const IROperand *rm_range_extra(const IRInstruction *in, int k) {
  if (in->op == IR_OP_STORE || in->op == IR_OP_MEMCPY_INLINE) {
    return &in->dest;
  }
  return &in->arguments[k];
}

static void rm_range_classify(RmRangeCtx *c, int i) {
  const IRInstruction *in = &c->fn->instructions[i];
  RmSel *s = c->s;
  c->code[i] = RM_RC_NONE;
  c->fixed[i] = rm_range_full();
  switch (in->op) {
  case IR_OP_ASSIGN:
    c->code[i] = RM_RC_COPY;
    break;
  case IR_OP_BINARY:
  case IR_OP_UNARY:
    c->code[i] = rm_range_operator(in);
    c->fixed[i] = rm_range_shape(s, in, &c->width[i]);
    break;
  case IR_OP_CAST:
    c->fixed[i] = rm_range_cast_target(c, in, &c->code[i]);
    break;
  case IR_OP_SELECT:
    c->code[i] = in->argument_count >= 1 ? RM_RC_SELECT : RM_RC_NONE;
    break;
  case IR_OP_LOAD:
    c->fixed[i] = rm_range_load(s, in);
    break;
  case IR_OP_CALL:
    if (!rv_is_builtin_call(s->p, in)) {
      c->fixed[i] = rm_range_meet(rm_range_plain(s, in),
                                  rm_program_result(s->p, in->text));
    }
    break;
  case IR_OP_CALL_INDIRECT:
  case IR_OP_ADDRESS_OF:
    c->fixed[i] = rm_range_plain(s, in);
    break;
  default:
    break;
  }
}

static int rm_range_index(RmRangeCtx *c) {
  const IRInstruction *code = c->fn->instructions;
  size_t n = (size_t)c->n;
  int nx = 0;
  int i;
  int k;
  for (i = 0; i < c->n; i++) {
    if (!rm_range_known(&code[i])) {
      return 0;
    }
    nx += rm_range_extras(&code[i]);
  }
  c->code = malloc(n + 1);
  c->width = malloc((n + 1) * sizeof(int));
  c->fixed = malloc((n + 1) * sizeof(RmRange));
  c->dest = malloc((n + 1) * sizeof(int));
  c->opv = malloc((2 * n + 1) * sizeof(int));
  c->opr = malloc((2 * n + 1) * sizeof(RmRange));
  c->extra_of = malloc((n + 1) * sizeof(int));
  c->extra = malloc(((size_t)nx + 1) * sizeof(RmExtraUse));
  if (!c->code || !c->width || !c->fixed || !c->dest || !c->opv ||
      !c->opr || !c->extra_of || !c->extra) {
    return 0;
  }
  for (i = 0; i < c->n; i++) {
    const IRInstruction *in = &code[i];
    int extras = rm_range_extras(in);
    c->width[i] = RV_SLOT;
    rm_range_classify(c, i);
    c->dest[i] = rm_upper_dest(c->s, in);
    rm_range_resolve(c, &in->lhs, &c->opv[2 * i], &c->opr[2 * i]);
    rm_range_resolve(c, &in->rhs, &c->opv[2 * i + 1], &c->opr[2 * i + 1]);
    c->extra_of[i] = extras ? c->nx : RM_NONE;
    for (k = 0; k < extras; k++) {
      RmExtraUse *x = &c->extra[c->nx++];
      x->at = i;
      x->k = k;
      rm_range_resolve(c, rm_range_extra(in, k), &x->value, &x->fixed);
    }
  }
  return 1;
}

static int rm_range_read_value(const RmRangeCtx *c, int use) {
  if (use >= 2 * c->n) {
    return c->extra[use - 2 * c->n].value;
  }
  if (c->fn->instructions[use / 2].op == IR_OP_DECLARE_LOCAL) {
    return RM_NONE;
  }
  return c->opv[use];
}

static int rm_range_tables(RmRangeCtx *c) {
  size_t nv = (size_t)c->nv;
  int uses = 2 * c->n + c->nx;
  int total = 0;
  int u;
  int i;
  c->def_start = calloc(nv + 2, sizeof(int));
  c->use_start = calloc(nv + 2, sizeof(int));
  c->def_at = malloc(((size_t)c->n + 1) * sizeof(int));
  c->use_at = malloc(((size_t)uses + 1) * sizeof(int));
  if (!c->def_start || !c->use_start || !c->def_at || !c->use_at) {
    return 0;
  }
  for (i = 0; i < c->n; i++) {
    if (c->dest[i] != RM_NONE) {
      c->def_start[c->dest[i] + 1]++;
    }
  }
  for (i = 0; i < c->nv; i++) {
    total += c->def_start[i + 1];
    c->def_start[i + 1] = total - c->def_start[i + 1];
  }
  for (i = 0; i < c->n; i++) {
    if (c->dest[i] != RM_NONE) {
      c->def_at[c->def_start[c->dest[i] + 1]++] = i;
    }
  }
  for (u = 0; u < uses; u++) {
    int value = rm_range_read_value(c, u);
    if (value != RM_NONE) {
      c->use_start[value + 1]++;
    }
  }
  total = 0;
  for (i = 0; i < c->nv; i++) {
    total += c->use_start[i + 1];
    c->use_start[i + 1] = total - c->use_start[i + 1];
  }
  for (u = 0; u < uses; u++) {
    int value = rm_range_read_value(c, u);
    if (value != RM_NONE) {
      c->use_at[c->use_start[value + 1]++] = u;
    }
  }
  return 1;
}

static int rm_range_seeds(RmRangeCtx *c) {
  RmSel *s = c->s;
  size_t nv = (size_t)c->nv;
  size_t k;
  int v;
  c->x = malloc((nv + 1) * sizeof(RmRange));
  c->y = malloc((nv + 1) * sizeof(RmRange));
  c->seed = malloc((nv + 1) * sizeof(RmRange));
  c->fit = malloc((nv + 1) * sizeof(RmRange));
  c->grow = calloc(2 * nv + 2, 1);
  if (!c->x || !c->y || !c->seed || !c->fit || !c->grow) {
    return 0;
  }
  for (v = 0; v < c->nv; v++) {
    const RvValue *value = &s->f.values[v];
    c->floats |= rv_type_is_float(value->type);
    c->seed[v] = rm_range_none();
    c->fit[v] = value->kind == RV_VAL_TEMP ? rm_range_full()
                                           : rm_range_type(s, value->type);
  }
  for (k = 0; k < c->fn->parameter_count; k++) {
    RvValue *value = rv_value(&s->f, c->fn->parameter_names[k]);
    int idx = value ? (int)(value - s->f.values) : RM_NONE;
    if (idx != RM_NONE && s->home[idx] != RM_NONE) {
      c->seed[idx] = rm_range_fit(
          rm_program_param(s->p, c->fn->name, (int)k),
          rm_range_type(s, value->type));
      if (rm_range_empty(c->seed[idx])) {
        c->seed[idx] = rm_range_type(s, value->type);
      }
    }
  }
  for (v = 0; v < c->nv; v++) {
    c->x[v] = c->seed[v];
  }
  return !c->floats;
}

static RmRange rm_range_arith(int code, RmRange a, RmRange b, int bits,
                              int is_unsigned) {
  switch (code) {
  case RM_RC_ADD:
    return rm_range_add(a, b);
  case RM_RC_SUB:
    return rm_range_sub(a, b);
  case RM_RC_MUL:
    return rm_range_mul(a, b);
  case RM_RC_AND:
    return rm_range_and(a, b);
  case RM_RC_OR:
    return rm_range_or(a, b);
  case RM_RC_XOR:
    return rm_range_xor(a, b);
  case RM_RC_SHL:
    return rm_range_shift_left(a, b, bits);
  case RM_RC_SHR:
    return rm_range_shift_right(a, b, bits, is_unsigned);
  case RM_RC_DIV:
    return rm_range_divide(a, b, is_unsigned);
  default:
    return rm_range_remainder(a, b, is_unsigned);
  }
}

static RmRange rm_range_binary(RmRangeCtx *c, int i) {
  const IRInstruction *in = &c->fn->instructions[i];
  int code = c->code[i];
  int width = c->width[i];
  RmRange type = c->fixed[i];
  RmRange a = rm_range_use(c, 2 * i, 0);
  RmRange b = rm_range_use(c, 2 * i + 1, 0);
  if (rm_range_empty(a) || rm_range_empty(b)) {
    return rm_range_none();
  }
  if (width < RV_SLOT &&
      (code == RM_RC_SHR || code == RM_RC_DIV || code == RM_RC_REM)) {
    RmRange canon = rm_range_width(width, in->is_unsigned != 0);
    if (!rm_range_within(a, canon) ||
        (code != RM_RC_SHR && !rm_range_within(b, canon))) {
      return type;
    }
  }
  return rm_range_fit(
      rm_range_arith(code, a, b, width * 8, in->is_unsigned != 0), type);
}

static RmRange rm_range_one(RmRangeCtx *c, int i) {
  RmRange a = rm_range_use(c, 2 * i, 0);
  if (rm_range_empty(a)) {
    return a;
  }
  switch (c->code[i]) {
  case RM_RC_NEG:
    return rm_range_fit(rm_range_negate(a), c->fixed[i]);
  case RM_RC_NOT:
    return rm_range_fit(rm_range_invert(a), c->fixed[i]);
  case RM_RC_CAST:
    return rm_range_fit(a, c->fixed[i]);
  default:
    return a;
  }
}

RmRange rm_range_def(RmRangeCtx *c, int i) {
  int code = c->code[i];
  if (code >= RM_RC_ADD && code <= RM_RC_REM) {
    return rm_range_binary(c, i);
  }
  if (code >= RM_RC_LT && code <= RM_RC_TRUTH) {
    return rm_range_make(0, 1);
  }
  if (code == RM_RC_SELECT) {
    return rm_range_join(rm_range_use(c, 2 * i + 1, 0),
                         rm_range_use(c, 2 * c->n + c->extra_of[i], 0));
  }
  if (code == RM_RC_NONE) {
    return c->fixed[i];
  }
  return rm_range_one(c, i);
}

static void rm_range_marks(RmRangeCtx *c) {
  static const int64_t fixed[] = {INT64_MIN, -RM_RANGE_I32 - 1, -32768, -1,
                                  0,         1,                 255,    32767,
                                  65535,     RM_RANGE_I32,      RM_RANGE_U32,
                                  INT64_MAX};
  int count = 0;
  int i;
  int k;
  for (k = 0; k < (int)(sizeof(fixed) / sizeof(fixed[0])); k++) {
    c->marks[count++] = fixed[k];
  }
  for (i = 0; i < c->n && count + 3 <= RM_RANGE_MARKS; i++) {
    int slot;
    if (c->code[i] < RM_RC_LT || c->code[i] > RM_RC_NE) {
      continue;
    }
    slot = c->opv[2 * i] == RM_NONE ? 2 * i : 2 * i + 1;
    if (c->opv[slot] != RM_NONE || c->opr[slot].lo != c->opr[slot].hi) {
      continue;
    }
    c->marks[count++] = c->opr[slot].lo;
    if (c->opr[slot].lo > INT64_MIN) {
      c->marks[count++] = c->opr[slot].lo - 1;
    }
    if (c->opr[slot].lo < INT64_MAX) {
      c->marks[count++] = c->opr[slot].lo + 1;
    }
  }
  for (i = 1; i < count; i++) {
    int64_t v = c->marks[i];
    for (k = i; k > 0 && c->marks[k - 1] > v; k--) {
      c->marks[k] = c->marks[k - 1];
    }
    c->marks[k] = v;
  }
  c->mark_count = count;
}

static int64_t rm_range_mark_up(const RmRangeCtx *c, int64_t hi, int step) {
  int k;
  if (step > RM_RANGE_MARK_STEPS) {
    if (hi <= RM_RANGE_I32) {
      return RM_RANGE_I32;
    }
    return hi <= RM_RANGE_U32 ? RM_RANGE_U32 : INT64_MAX;
  }
  for (k = 0; k < c->mark_count; k++) {
    if (c->marks[k] >= hi) {
      return c->marks[k];
    }
  }
  return INT64_MAX;
}

static int64_t rm_range_mark_down(const RmRangeCtx *c, int64_t lo, int step) {
  int k;
  if (step > RM_RANGE_MARK_STEPS) {
    return lo >= -RM_RANGE_I32 - 1 ? -RM_RANGE_I32 - 1 : INT64_MIN;
  }
  for (k = c->mark_count - 1; k >= 0; k--) {
    if (c->marks[k] <= lo) {
      return c->marks[k];
    }
  }
  return INT64_MIN;
}

static RmRange rm_range_widen(RmRangeCtx *c, int value, RmRange next) {
  RmRange old = c->x[value];
  unsigned char *grow = &c->grow[2 * value];
  if (rm_range_empty(old)) {
    return next;
  }
  if (next.hi > old.hi && grow[0] < 255 && ++grow[0] > RM_RANGE_PATIENCE) {
    next.hi = rm_range_mark_up(c, next.hi, grow[0] - RM_RANGE_PATIENCE);
  }
  if (next.lo < old.lo && grow[1] < 255 && ++grow[1] > RM_RANGE_PATIENCE) {
    next.lo = rm_range_mark_down(c, next.lo, grow[1] - RM_RANGE_PATIENCE);
  }
  return next;
}

static int rm_range_ascend(RmRangeCtx *c) {
  int sweeps = 0;
  int changed = 1;
  int i;
  while (changed) {
    if (++sweeps > RM_RANGE_SWEEPS || !rm_range_spend(c, c->n)) {
      return 0;
    }
    changed = 0;
    for (i = 0; i < c->n; i++) {
      int d = c->dest[i];
      RmRange r;
      if (d == RM_NONE) {
        continue;
      }
      r = rm_range_fit(rm_range_def(c, i), c->fit[d]);
      if (rm_range_within(r, c->x[d])) {
        continue;
      }
      c->x[d] = rm_range_widen(c, d, rm_range_join(c->x[d], r));
      changed = 1;
    }
  }
  return 1;
}

static int rm_range_descend(RmRangeCtx *c) {
  int i;
  int v;
  if (!rm_range_spend(c, c->n)) {
    return 0;
  }
  for (v = 0; v < c->nv; v++) {
    c->y[v] = c->seed[v];
  }
  for (i = 0; i < c->n; i++) {
    int d = c->dest[i];
    if (d != RM_NONE) {
      c->y[d] = rm_range_join(c->y[d],
                              rm_range_fit(rm_range_def(c, i), c->fit[d]));
    }
  }
  for (v = 0; v < c->nv; v++) {
    c->x[v] = rm_range_meet(c->x[v], c->y[v]);
  }
  return 1;
}

static int rm_range_solve(RmRangeCtx *c) {
  int round;
  int k;
  rm_range_marks(c);
  if (!rm_range_ascend(c)) {
    return 0;
  }
  for (k = 0; k < RM_RANGE_NARROWINGS; k++) {
    if (!rm_range_descend(c)) {
      return 1;
    }
  }
  if (rm_pass_skipped("sums") || !rm_range_loops(c)) {
    return 1;
  }
  for (round = 0; round < RM_RANGE_SUM_ROUNDS; round++) {
    if (!rm_range_sums(c)) {
      break;
    }
    for (k = 0; k < RM_RANGE_NARROWINGS - 1; k++) {
      if (!rm_range_descend(c)) {
        return 1;
      }
    }
  }
  return 1;
}

static int rm_range_nonneg_division(RmRangeCtx *c, int i) {
  const IRInstruction *in = &c->fn->instructions[i];
  int width = c->width[i];
  int64_t top = width >= RV_SLOT || width < 1
                    ? INT64_MAX
                    : (int64_t)(((uint64_t)1 << (8 * width - 1)) - 1);
  RmRange a;
  if (in->op != IR_OP_BINARY || in->is_float || in->is_unsigned ||
      !in->text || (strcmp(in->text, "/") != 0 && strcmp(in->text, "%") != 0) ||
      in->rhs.kind != IR_OPERAND_INT || in->rhs.int_value < 1 ||
      in->rhs.int_value > top) {
    return 0;
  }
  a = rm_range_use(c, 2 * i, 0);
  return !rm_range_empty(a) && a.lo >= 0 && a.hi <= top;
}

static int rm_range_check_proven(RmRangeCtx *c, int i) {
  const IRInstruction *in = &c->fn->instructions[i];
  const IRInstruction *next = i + 1 < c->n ? in + 1 : NULL;
  RmRange a;
  if (in->op == IR_OP_BRANCH_ZERO && in->text &&
      (strcmp(in->text, "rv_cold_null") == 0 ||
       strcmp(in->text, "rv_cold_divide") == 0)) {
    a = rm_range_use(c, 2 * i, 0);
    return !rm_range_empty(a) && (a.lo > 0 || a.hi < 0);
  }
  if (!next || in->op != IR_OP_BINARY || !in->is_unsigned || !in->text ||
      strcmp(in->text, "<") != 0 || in->rhs.kind != IR_OPERAND_INT ||
      next->op != IR_OP_BRANCH_ZERO || !next->text ||
      strcmp(next->text, "rv_cold_bounds") != 0) {
    return 0;
  }
  a = rm_range_use(c, 2 * i, 0);
  return !rm_range_empty(a) && a.lo >= 0 && a.hi < in->rhs.int_value;
}

static int rm_range_decided(RmRangeCtx *c, int i) {
  const IRInstruction *in = &c->fn->instructions[i];
  RmRange a;
  RmRange b;
  if (rm_objective() == RM_OBJECTIVE_SPEED || in->op != IR_OP_BINARY ||
      in->is_float || in->is_volatile || !in->text) {
    return 0;
  }
  if (strcmp(in->text, "<") != 0 && strcmp(in->text, ">") != 0 &&
      strcmp(in->text, "<=") != 0 && strcmp(in->text, ">=") != 0) {
    return 0;
  }
  if ((in->lhs.kind != IR_OPERAND_INT && c->opv[2 * i] == RM_NONE) ||
      (in->rhs.kind != IR_OPERAND_INT && c->opv[2 * i + 1] == RM_NONE)) {
    return 0;
  }
  a = rm_range_use(c, 2 * i, 0);
  b = rm_range_use(c, 2 * i + 1, 0);
  if (rm_range_empty(a) || rm_range_empty(b) ||
      (in->is_unsigned && (a.lo < 0 || b.lo < 0))) {
    return 0;
  }
  if (strcmp(in->text, "<") == 0) {
    return a.hi < b.lo ? 4 : a.lo >= b.hi ? 8 : 0;
  }
  if (strcmp(in->text, ">") == 0) {
    return a.lo > b.hi ? 4 : a.hi <= b.lo ? 8 : 0;
  }
  if (strcmp(in->text, "<=") == 0) {
    return a.hi <= b.lo ? 4 : a.lo > b.hi ? 8 : 0;
  }
  return a.lo >= b.hi ? 4 : a.hi < b.lo ? 8 : 0;
}

static int rm_range_export(RmRangeCtx *c) {
  RmSel *s = c->s;
  RmRanges *out = calloc(1, sizeof(*out));
  int i;
  int k;
  if (!out) {
    return 0;
  }
  out->value = c->x;
  out->count = (size_t)c->nv;
  out->result = rm_range_none();
  out->args = malloc(((size_t)c->nx + 1) * sizeof(*out->args));
  out->nonneg = calloc((size_t)c->n + 1, 1);
  s->ranges = out;
  for (i = 0; out->nonneg && i < c->n; i++) {
    out->nonneg[i] |= (unsigned char)rm_range_decided(c, i);
    out->nonneg[i] |= (unsigned char)(rm_range_nonneg_division(c, i) |
                                      (rm_range_check_proven(c, i) << 1));
    if ((out->nonneg[i] & 2) && i + 1 < c->n &&
        c->fn->instructions[i].op == IR_OP_BINARY) {
      out->nonneg[i + 1] |= 2;
    }
  }
  for (i = 0; out->args && i < c->n; i++) {
    const IRInstruction *in = &c->fn->instructions[i];
    int extras = in->op == IR_OP_CALL ? (int)in->argument_count : 0;
    if (in->op == IR_OP_RETURN && in->lhs.kind != IR_OPERAND_NONE) {
      out->result = rm_range_join(out->result, rm_range_use(c, 2 * i, 0));
    }
    for (k = 0; k < extras; k++) {
      RmRangeArg *arg = &out->args[out->arg_count++];
      arg->at = i;
      arg->k = k;
      arg->range = rm_range_use(c, 2 * c->n + c->extra_of[i] + k, 0);
    }
  }
  c->x = NULL;
  if (rv_type_is_aggregate(s->f.return_type) ||
      rv_type_is_float(s->f.return_type)) {
    out->result = rm_range_full();
  } else {
    out->result = rm_range_fit(out->result,
                               rm_range_type(s, s->f.return_type));
  }
  return 1;
}

static void rm_range_release(RmRangeCtx *c) {
  free(c->code);
  free(c->width);
  free(c->fixed);
  free(c->dest);
  free(c->opv);
  free(c->opr);
  free(c->extra_of);
  free(c->extra);
  free(c->block_of);
  free(c->first);
  free(c->succ);
  free(c->pred_start);
  free(c->pred);
  free(c->idom);
  free(c->pre);
  free(c->post);
  free(c->rpo);
  free(c->def_start);
  free(c->def_at);
  free(c->use_start);
  free(c->use_at);
  free(c->use_first);
  free(c->links);
  free(c->guards);
  free(c->guards_of);
  free(c->taint);
  free(c->stack);
  free(c->x);
  free(c->y);
  free(c->seed);
  free(c->fit);
  free(c->grow);
  free(c->loop_head);
  free(c->loop_parent);
  free(c->block_loop);
  free(c->loop_trips);
  free(c->loop_counter);
}

void rm_ranges_plan(RmSel *s) {
  RmRangeCtx *c;
  if ((s->word != 4 && s->word != 8) || rm_pass_skipped("ranges") ||
      s->f.fn->instruction_count > (size_t)RM_RANGE_INSTRUCTIONS) {
    return;
  }
  c = calloc(1, sizeof(*c));
  if (!c) {
    return;
  }
  c->s = s;
  c->fn = s->f.fn;
  c->n = (int)s->f.fn->instruction_count;
  c->nv = (int)s->f.value_count;
  c->work_limit = RM_RANGE_WORK_BASE +
                  (int64_t)RM_RANGE_WORK_PER_INSTRUCTION * c->n;
  if (rm_range_index(c) && rm_range_cfg(c) && rm_range_tables(c) &&
      rm_range_seeds(c) && rm_range_guards(c) && rm_range_solve(c)) {
    (void)rm_range_export(c);
  }
  s->range_stopped = c->work > c->work_limit;
  rm_range_release(c);
  free(c);
}

void rm_ranges_free(RmSel *s) {
  if (s->ranges) {
    free(s->ranges->value);
    free(s->ranges->args);
    free(s->ranges->nonneg);
    free(s->ranges);
    s->ranges = NULL;
  }
}

RmUpper rm_ranges_upper(const RmSel *s, int idx) {
  RmRange r;
  int zero;
  int sign;
  if (!s->ranges || idx < 0 || (size_t)idx >= s->ranges->count) {
    return RM_UPPER_ANY;
  }
  r = s->ranges->value[idx];
  if (rm_range_empty(r)) {
    return RM_UPPER_ANY;
  }
  zero = r.lo >= 0 && r.hi <= RM_RANGE_U32;
  sign = r.lo >= -RM_RANGE_I32 - 1 && r.hi <= RM_RANGE_I32;
  if (zero && sign) {
    return RM_UPPER_ZERO_SIGN;
  }
  if (zero) {
    return RM_UPPER_ZERO;
  }
  return sign ? RM_UPPER_SIGN : RM_UPPER_ANY;
}

int rm_division_nonneg(const RmSel *s, const IRInstruction *in) {
  const IRFunction *fn = s->f.fn;
  size_t at;
  if (!s->ranges || !s->ranges->nonneg || !fn || in < fn->instructions ||
      in >= fn->instructions + fn->instruction_count) {
    return 0;
  }
  at = (size_t)(in - fn->instructions);
  return s->ranges->nonneg[at] & 1;
}

int rm_check_proven(const RmSel *s, const IRInstruction *in) {
  const IRFunction *fn = s->f.fn;
  if (!s->ranges || !s->ranges->nonneg || !fn || in < fn->instructions ||
      in >= fn->instructions + fn->instruction_count) {
    return 0;
  }
  return (s->ranges->nonneg[in - fn->instructions] & 2) != 0;
}

int rm_compare_decided(const RmSel *s, const IRInstruction *in) {
  const IRFunction *fn = s->f.fn;
  int bits;
  if (!s->ranges || !s->ranges->nonneg || !fn || in < fn->instructions ||
      in >= fn->instructions + fn->instruction_count) {
    return 0;
  }
  bits = s->ranges->nonneg[in - fn->instructions];
  return (bits & 4) ? 1 : (bits & 8) ? 2 : 0;
}
