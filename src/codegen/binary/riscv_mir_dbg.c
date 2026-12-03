#include "codegen/binary/riscv_mir_sel.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#define RM_DBG_DEFS 128

size_t rm_dbg_base(const char *name) {
  size_t length = strlen(name);
  size_t k = length;
  while (k > 0 && isdigit((unsigned char)name[k - 1])) {
    k--;
  }
  if (k < length && k >= 6 && strncmp(name + k - 5, "__ssa", 5) == 0) {
    return k - 5;
  }
  return length;
}

static int rm_dbg_source(const IROperand *op) {
  return (op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL) &&
         op->name && op->name[0] != '%' && op->name[0] != '.' &&
         (strncmp(op->name, "__", 2) != 0 ||
          strncmp(op->name, "__inl_", 6) == 0);
}

static int rm_dbg_same(const IROperand *a, const IROperand *b) {
  size_t length;
  if (!rm_dbg_source(a) || !rm_dbg_source(b)) {
    return 0;
  }
  length = rm_dbg_base(a->name);
  return length == rm_dbg_base(b->name) &&
         strncmp(a->name, b->name, length) == 0;
}

static int rm_dbg_first(const RvProgram *p, size_t from, const char *name) {
  size_t length = rm_dbg_base(name);
  size_t k;
  for (k = from; k < p->debug_def_count; k++) {
    if (p->debug_defs[k].length == length &&
        strncmp(p->debug_defs[k].name, name, length) == 0) {
      return 0;
    }
  }
  return 1;
}

static int rm_dbg_add(RmSel *s, const IROperand *op, const RmInst *in,
                      int optional, int narrow, int half) {
  RvProgram *p = s->p;
  RvDebugDef *d;
  if (p->debug_def_count == p->debug_def_cap) {
    size_t cap = p->debug_def_cap ? p->debug_def_cap * 2 : 64;
    RvDebugDef *grown = realloc(p->debug_defs, cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    p->debug_defs = grown;
    p->debug_def_cap = cap;
  }
  d = &p->debug_defs[p->debug_def_count];
  optional = optional && in && (in->kind == RM_MV || in->kind == RM_EXT);
  p->debug_def_count++;
  d->name = op->name;
  d->length = rm_dbg_base(op->name);
  d->kind = in ? in->kind : 0xff;
  d->op = in ? in->op : 0;
  d->imm = in ? in->imm : 0;
  d->group = s->info->debug_def_first;
  d->owner = s->info;
  d->narrow = (unsigned char)narrow;
  d->optional = (unsigned char)optional;
  d->half = (unsigned char)half;
  return 1;
}

static int rm_dbg_defines(const RmInst *in, int reg) {
  int defs[RM_DBG_DEFS];
  int n = rm_defs(in, defs);
  int k;
  for (k = 0; k < n; k++) {
    if (defs[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static int rm_dbg_straight(const RmFunc *m, int lo, int hi, int reg) {
  int defs = 0;
  int k;
  for (k = lo; k < hi; k++) {
    const RmInst *in = &m->code[k];
    if (in->kind == RM_LABEL || in->kind == RM_BRANCH ||
        in->kind == RM_JUMP || in->kind == RM_TABLE || in->kind == RM_RET) {
      return 0;
    }
    defs += rm_dbg_defines(in, reg);
  }
  return defs == 1;
}

static int rm_dbg_result(const RmFunc *m, int k, int start) {
  int j;
  for (j = k - 1; j >= start; j--) {
    const RmInst *in = &m->code[j];
    if (in->kind == RM_CALL) {
      return !in->dbg && rm_is_vreg(m->code[k].rd) &&
                     !(in->flags & (RM_F_ROUTINE | RM_F_TAIL | RM_F_ASM |
                                    RM_F_INX))
                 ? j
                 : k;
    }
    if (rm_dbg_defines(in, RISCV_A0) || in->kind == RM_LABEL ||
        in->kind == RM_BRANCH || in->kind == RM_JUMP) {
      return k;
    }
  }
  return k;
}

static int rm_dbg_bits(const RmInst *in, int size) {
  return in->kind == RM_OP &&
         ((in->op == RISCV_OP_FMV_X_W && size == 4) ||
          (in->op == RISCV_OP_FMV_X_D && size == 8));
}

static int rm_dbg_copies(const RmInst *in, int size) {
  return in->kind == RM_MV || rm_dbg_bits(in, size) ||
         (in->kind == RM_EXT && size > 0 && in->width >= size);
}

static int rm_dbg_chain(const RmFunc *m, int k, int start, int size) {
  int at = k;
  int j;
  while (rm_dbg_copies(&m->code[at], size) && rm_is_vreg(m->code[at].rs1)) {
    int reg = m->code[at].rs1;
    for (j = at - 1; j >= start; j--) {
      if (rm_dbg_defines(&m->code[j], reg)) {
        break;
      }
    }
    if (j < start || !rm_dbg_copies(&m->code[j], size) || m->code[j].dbg ||
        !rm_dbg_straight(m, j, at, reg) ||
        !rm_dbg_straight(m, start, j + 1, reg)) {
      return at;
    }
    at = j;
  }
  return at;
}

static int rm_dbg_producer(const RmFunc *m, int k, int start, int prev,
                           const IROperand *from, int size) {
  const RmInst *copy = &m->code[k];
  int j;
  if (from && from->kind == IR_OPERAND_TEMP && from->name &&
      (from->name[0] == '.' || from->name[0] == '%') && prev < start) {
    start = prev;
  }
  if (rm_dbg_copies(copy, size)) {
    int at = rm_dbg_chain(m, k, start, size);
    if (m->code[at].kind == RM_MV && m->code[at].rs1 == RISCV_A0 &&
        size > 0 && size <= m->xlen / 8 &&
        rm_dbg_result(m, at, start) != at) {
      return rm_dbg_result(m, at, start);
    }
    if (at != k && m->code[at].kind != RM_EXT) {
      k = at;
      copy = &m->code[k];
    }
  }
  if ((copy->kind != RM_MV && copy->kind != RM_EXT &&
       !rm_dbg_bits(copy, size)) ||
      !rm_is_vreg(copy->rs1)) {
    return k;
  }
  for (j = k - 1; j >= start; j--) {
    if (rm_dbg_defines(&m->code[j], copy->rs1)) {
      return !m->code[j].dbg && rm_dbg_straight(m, j, k, copy->rs1) &&
                     rm_dbg_straight(m, start, j + 1, copy->rs1)
                 ? j
                 : k;
    }
  }
  return k;
}

static int rm_dbg_tag(RmSel *s, const IRInstruction *in,
                      const IROperand *op, int start, int home, int size,
                      int first, int half) {
  int narrow = size > 0 && size <= 4;
  int k;
  if (!rm_is_vreg(home) || !rm_dbg_straight(s->m, start, s->m->count, home)) {
    return rm_dbg_add(s, op, NULL, 0, 0, half);
  }
  for (k = s->m->count - 1; k >= start; k--) {
    if (rm_dbg_defines(&s->m->code[k], home)) {
      int j = rm_dbg_producer(s->m, k, start, s->dbg_prev,
                              in->op == IR_OP_ASSIGN ? &in->lhs : NULL, size);
      RmInst *made = &s->m->code[j];
      if (made->dbg) {
        break;
      }
      made->dbg = (int)s->p->debug_def_count + 1;
      return rm_dbg_add(s, op, made, first && j == k, narrow, half);
    }
  }
  return rm_dbg_add(s, op, NULL, 0, 0, half);
}

static int rm_dbg_float(const RmSel *s, const RvValue *v, const char *name) {
  const MtlcType *t = v && v->type ? v->type : NULL;
  if (!t) {
    return 0;
  }
  return rv_type_is_float(t) ||
         rv_type_is_float(ir_program_source_type(s->p->prog, s->f.fn->name,
                                                 name, t));
}

static int rm_dbg_hard(const RmSel *s) {
  return !riscv_float_in_x() &&
         (riscv_emit_extensions(s->p->e) & RISCV_EXT_D) != 0;
}

static int rm_dbg_lost(RmSel *s, const IRInstruction *in,
                       const IROperand *op, int start, int home, int first) {
  RmInst lost;
  RvValue *v = rv_value(&s->f, in->dest.name);
  RmUpper upper = (RmUpper)s->upper[rm_value_index(s, v)];
  memset(&lost, 0, sizeof(lost));
  lost.kind = upper == RM_UPPER_ZERO || upper == RM_UPPER_ZERO_SIGN ? 0xfc
                                                                   : 0xfd;
  return rm_dbg_tag(s, in, op, start, home, 0, first, 1) &&
         rm_dbg_add(s, op, &lost, 0, 0, 2);
}

static int rm_dbg_one(RmSel *s, const IRInstruction *in, int start) {
  IROperand named = in->dest;
  const IROperand *op = &named;
  const char *alias = ir_function_debug_alias(s->f.fn, in->dest.name);
  RvValue *v;
  int home = RM_NONE;
  int hi = RM_NONE;
  int size = 0;
  int first;
  int isf;
  if (alias) {
    named.name = (char *)alias;
  }
  if (in->op == IR_OP_STORE || in->op == IR_OP_MEMCPY_INLINE ||
      in->op == IR_OP_DECLARE_LOCAL || !rm_dbg_source(op) ||
      (in->op == IR_OP_ASSIGN && rm_dbg_same(op, &in->lhs))) {
    return 1;
  }
  v = rv_value(&s->f, in->dest.name);
  if (v && v->kind != RV_VAL_GLOBAL && v->kind != RV_VAL_CONST &&
      v->kind != RV_VAL_FUNC &&
      (size_t)rm_value_index(s, v) < s->dbg_values) {
    home = s->home[rm_value_index(s, v)];
    hi = s->word == 4 && s->home_hi ? s->home_hi[rm_value_index(s, v)]
                                    : RM_NONE;
    size = v->type ? (int)mtlc_type_size(v->type) : 0;
  }
  first = !s->dbg_flow &&
          rm_dbg_first(s->p, s->info->debug_def_first, op->name);
  isf = alias || rm_dbg_float(s, v, in->dest.name);
  if (hi != RM_NONE && size == 8 &&
      !(isf && rm_dbg_hard(s))) {
    return rm_dbg_tag(s, in, op, start, home, 0, first, 1) &&
           rm_dbg_tag(s, in, op, start, hi, 0, first, 2);
  }
  if (s->word == 4 && size == 8 && v && v->type && !isf &&
      !rv_type_is_aggregate(v->type)) {
    return rm_dbg_lost(s, in, op, start, home, first);
  }
  return rm_dbg_tag(s, in, op, start, home, size, first, 0);
}

int rm_dbg_note(RmSel *s, const IRInstruction *in, int count, int start) {
  int k;
  if (!s->p->debug_locals || s->m->failed) {
    return 1;
  }
  for (k = 0; k < count; k++) {
    if (!rm_dbg_one(s, &in[k], start)) {
      return rm_decline(s, "out of memory noting variables");
    }
  }
  for (k = start; k < s->m->count; k++) {
    if (s->m->code[k].kind == RM_LABEL) {
      s->dbg_flow = 1;
    }
  }
  s->dbg_prev = start;
  return 1;
}

static void rm_dbg_params(RmSel *s) {
  size_t i;
  for (i = 0; s->word == 4 && s->home_hi && i < s->f.fn->parameter_count;
       i++) {
    RvValue *v = rv_value(&s->f, s->f.fn->parameter_names[i]);
    IROperand op;
    RmInst at;
    int idx;
    RmUpper upper;
    if (!v || !v->type || mtlc_type_size(v->type) != 8 ||
        rv_type_is_aggregate(v->type) ||
        (rm_dbg_float(s, v, v->name) && rm_dbg_hard(s))) {
      continue;
    }
    idx = rm_value_index(s, v);
    if ((size_t)idx >= s->dbg_values || s->home_hi[idx] != RM_NONE) {
      continue;
    }
    upper = (RmUpper)s->upper[idx];
    memset(&op, 0, sizeof(op));
    op.kind = IR_OPERAND_SYMBOL;
    op.name = (char *)v->name;
    memset(&at, 0, sizeof(at));
    at.kind = upper == RM_UPPER_ZERO || upper == RM_UPPER_ZERO_SIGN ? 0xfb
                                                                    : 0xfa;
    if (rm_dbg_source(&op) && !rm_dbg_add(s, &op, &at, 0, 0, 2)) {
      rm_decline(s, "out of memory noting variables");
      return;
    }
  }
}

void rm_dbg_begin(RmSel *s) {
  size_t i;
  if (!s->p->debug_locals) {
    return;
  }
  s->info->debug_def_first = s->p->debug_def_count;
  for (i = 0; i < s->f.value_count && i < s->dbg_values; i++) {
    const RvValue *v = &s->f.values[i];
    IROperand op;
    RmInst at;
    if (v->kind != RV_VAL_LOCAL || s->obj[i] == RM_NONE || !v->name) {
      continue;
    }
    memset(&op, 0, sizeof(op));
    op.kind = IR_OPERAND_SYMBOL;
    op.name = (char *)v->name;
    memset(&at, 0, sizeof(at));
    at.kind = 0xfe;
    at.imm = s->obj[i];
    if (rm_dbg_source(&op) && !rm_dbg_add(s, &op, &at, 0, 0, 0)) {
      rm_decline(s, "out of memory noting variables");
      return;
    }
  }
  rm_dbg_params(s);
}
