#include "isa/isa.h"
#include "ir/ir_smt.h"

#include <stdlib.h>
#include <string.h>

#define EFFECT_CONFLICTS 200000u
#define STATE_BASE 0x100000ull
#define FRAME_BASE 0x40000000ull
#define MAX_CALLS 64
#define MAX_PINS 256
#define MAX_ELEMENT 8
#define MAX_FACTS 80
#define MAX_UNITS 128

IRFunction *ir_program_find_function(IRProgram *program, const char *name);

typedef struct {
  SmtTerm *bytes;
  SmtTerm operand[ISA_MAX_OPERANDS][MAX_ELEMENT];
  SmtTerm trap;
  SmtTerm reach[MAX_CALLS];
  SmtTerm args[MAX_CALLS][16];
  size_t arg_count[MAX_CALLS];
} Outcome;

typedef struct {
  SmtTerm memory;
  SmtTerm address;
  SmtTerm value;
} ReadMemo;

typedef struct {
  int a[MAX_FACTS];
  int b[MAX_FACTS];
  uint64_t value[MAX_FACTS];
  size_t count;
} Facts;

typedef struct {
  SmtCtx *ctx;
  const IsaDesc *desc;
  const IsaInsn *insn;
  SmtTerm m0;
  size_t size;
  SmtTerm *initial;
  SmtTerm value[ISA_MAX_OPERANDS][MAX_ELEMENT];
  size_t esize[ISA_MAX_OPERANDS];
  SmtTerm ops[ISA_MAX_OPERANDS];
  SmtTerm narrow[ISA_MAX_OPERANDS];
  unsigned narrow_bits[ISA_MAX_OPERANDS];
  SmtTerm *vars;
  size_t var_count;
  SmtTerm assume;
  SmtTerm alias;
  Outcome base;
  Outcome abs;
  const char *callee[MAX_CALLS];
  size_t call_count;
  SmtTerm pin_from[MAX_PINS];
  SmtTerm pin_to[MAX_PINS];
  size_t pins;
  SmtTerm *memo;
  uint32_t memo_limit;
  SmtTerm *abs_memo;
  unsigned char *taint;
  uint32_t abs_limit;
  ReadMemo *reads;
  size_t read_cap;
  size_t read_count;
  int undecided;
} Lift;

typedef struct {
  SmtTerm run1[MAX_ELEMENT];
  SmtTerm run2[MAX_ELEMENT];
  SmtTerm init1[MAX_ELEMENT];
  SmtTerm init2[MAX_ELEMENT];
  size_t width;
  SmtTerm probed;
} Unit;

static SmtTerm constant(Lift *l, uint64_t v) { return smt_bv_u64(l->ctx, 64, v); }

static int const_value(Lift *l, SmtTerm t, uint64_t *out) {
  uint64_t words[4];
  if (!smt_term_is_const(l->ctx, t) || !smt_term_const_words(l->ctx, t, words)) {
    return 0;
  }
  *out = words[0];
  return 1;
}

static int is_register(const IsaOperand *op) { return op->kind == ISA_OPERAND_REG; }

static int operand_index(Lift *l, SmtTerm t) {
  SmtCtx *ctx = l->ctx;
  unsigned keep = 64;
  for (int depth = 0; depth < 8; depth++) {
    SmtKind kind = smt_term_kind(ctx, t);
    for (size_t o = 0; o < l->insn->operand_count; o++) {
      if (l->narrow[o] && (t == l->narrow[o] || t == l->ops[o])) {
        return keep >= l->narrow_bits[o] ? (int)o : -1;
      }
    }
    if (kind == SMT_K_ZEXT) {
      t = smt_term_arg(ctx, t, 0);
      continue;
    }
    if (kind == SMT_K_EXTRACT && smt_term_param(ctx, t, 1) == 0) {
      unsigned width = smt_term_param(ctx, t, 0) + 1;
      keep = width < keep ? width : keep;
      t = smt_term_arg(ctx, t, 0);
      continue;
    }
    return -1;
  }
  return -1;
}

static SmtTerm canonical(Lift *l, SmtTerm t) {
  int o = operand_index(l, t);
  return o >= 0 ? l->ops[o] : t;
}

typedef struct {
  uint64_t constant;
  SmtTerm atom;
  uint64_t scale;
} Affine;

static int affine(Lift *l, SmtTerm t, Affine *out, int depth) {
  SmtCtx *ctx = l->ctx;
  SmtKind kind = smt_term_kind(ctx, t);
  unsigned n = smt_term_nargs(ctx, t);
  uint64_t value;
  out->constant = 0;
  out->atom = 0;
  out->scale = 0;
  if (depth > 32) {
    return 0;
  }
  if (const_value(l, t, &value)) {
    out->constant = value;
    return 1;
  }
  if ((kind == SMT_K_BVADD || kind == SMT_K_BVSUB) && n == 2) {
    Affine a;
    Affine b;
    if (!affine(l, smt_term_arg(ctx, t, 0), &a, depth + 1) ||
        !affine(l, smt_term_arg(ctx, t, 1), &b, depth + 1)) {
      return 0;
    }
    if (kind == SMT_K_BVSUB) {
      if (b.atom) {
        return 0;
      }
      out->constant = a.constant - b.constant;
      out->atom = a.atom;
      out->scale = a.scale;
      return 1;
    }
    if (a.atom && b.atom && a.atom != b.atom) {
      return 0;
    }
    out->constant = a.constant + b.constant;
    out->atom = a.atom ? a.atom : b.atom;
    out->scale = a.scale + b.scale;
    return 1;
  }
  if ((kind == SMT_K_BVMUL || kind == SMT_K_BVSHL) && n == 2) {
    Affine a;
    uint64_t k;
    SmtTerm left = smt_term_arg(ctx, t, 0);
    SmtTerm right = smt_term_arg(ctx, t, 1);
    if (kind == SMT_K_BVMUL && const_value(l, left, &k)) {
      SmtTerm swap = left;
      left = right;
      right = swap;
    }
    if (!const_value(l, right, &k) || !affine(l, left, &a, depth + 1)) {
      return 0;
    }
    if (kind == SMT_K_BVSHL) {
      if (k >= 64) {
        return 0;
      }
      k = 1ull << k;
    }
    out->constant = a.constant * k;
    out->atom = a.atom;
    out->scale = a.scale * k;
    return 1;
  }
  if (smt_sort_width(ctx, smt_term_sort(ctx, t)) != 64) {
    return 0;
  }
  out->atom = canonical(l, t);
  out->scale = 1;
  return 1;
}

static SmtTerm atom_is(Lift *l, SmtTerm atom, uint64_t value) {
  int o = operand_index(l, atom);
  if (o >= 0) {
    const IsaOperand *op = &l->insn->operands[o];
    uint64_t limit = op->kind == ISA_OPERAND_REG
                         ? (uint64_t)l->desc->classes[op->reg_class].count
                         : op->kind == ISA_OPERAND_NAMED
                               ? (uint64_t)l->desc->named[op->named].count
                               : UINT64_MAX;
    if (value >= limit) {
      return smt_false(l->ctx);
    }
  }
  return smt_eq(l->ctx, atom, constant(l, value));
}

static SmtTerm same_address(Lift *l, SmtTerm a, SmtTerm b) {
  SmtCtx *ctx = l->ctx;
  Affine x;
  Affine y;
  if (affine(l, a, &x, 0) && affine(l, b, &y, 0)) {
    if (!x.atom && !y.atom) {
      return x.constant == y.constant ? smt_true(ctx) : smt_false(ctx);
    }
    if (x.atom && !y.atom && x.scale) {
      uint64_t gap = y.constant - x.constant;
      return gap % x.scale ? smt_false(ctx) : atom_is(l, x.atom, gap / x.scale);
    }
    if (y.atom && !x.atom && y.scale) {
      uint64_t gap = x.constant - y.constant;
      return gap % y.scale ? smt_false(ctx) : atom_is(l, y.atom, gap / y.scale);
    }
    if (x.atom && y.atom && x.scale && x.scale == y.scale) {
      uint64_t gap = x.constant > y.constant ? x.constant - y.constant
                                             : y.constant - x.constant;
      if (gap == 0) {
        return x.atom == y.atom ? smt_true(ctx) : smt_eq(ctx, x.atom, y.atom);
      }
      if (gap % x.scale) {
        return smt_false(ctx);
      }
    }
  }
  return smt_eq(ctx, a, b);
}

static int operand_location(Lift *l, SmtTerm address, size_t *operand,
                            size_t *byte) {
  Affine a;
  if (!affine(l, address, &a, 0) || !a.atom) {
    return 0;
  }
  for (size_t o = 0; o < l->insn->operand_count; o++) {
    const IsaOperand *op = &l->insn->operands[o];
    uint64_t start;
    if (!is_register(op) || a.atom != l->ops[o] || a.scale != l->esize[o]) {
      continue;
    }
    start = STATE_BASE + l->desc->class_offset[op->reg_class];
    if (a.constant >= start && a.constant - start < l->esize[o]) {
      *operand = o;
      *byte = (size_t)(a.constant - start);
      return 1;
    }
  }
  return 0;
}

static SmtTerm flatten(Lift *l, SmtTerm t);

static SmtTerm read_memory(Lift *l, SmtTerm memory, SmtTerm address) {
  SmtCtx *ctx = l->ctx;
  SmtTerm out;
  SmtKind kind;
  uint64_t at;
  size_t operand;
  size_t byte;
  for (size_t i = 0; i < l->read_count; i++) {
    if (l->reads[i].memory == memory && l->reads[i].address == address) {
      return l->reads[i].value;
    }
  }
  kind = smt_term_kind(ctx, memory);
  if (kind == SMT_K_STORE) {
    SmtTerm where = flatten(l, smt_term_arg(ctx, memory, 1));
    SmtTerm value = flatten(l, smt_term_arg(ctx, memory, 2));
    SmtTerm hit = same_address(l, where, address);
    SmtTerm below = read_memory(l, smt_term_arg(ctx, memory, 0), address);
    out = hit == smt_false(ctx) ? below
          : hit == smt_true(ctx) ? value
                                 : smt_ite(ctx, hit, value, below);
  } else if (kind == SMT_K_ITE) {
    out = smt_ite(ctx, flatten(l, smt_term_arg(ctx, memory, 0)),
                  read_memory(l, smt_term_arg(ctx, memory, 1), address),
                  read_memory(l, smt_term_arg(ctx, memory, 2), address));
  } else if (memory == l->m0) {
    if (const_value(l, address, &at)) {
      out = at >= STATE_BASE && at - STATE_BASE < l->size
                ? l->initial[at - STATE_BASE]
                : smt_select(ctx, memory, address);
    } else if (operand_location(l, address, &operand, &byte)) {
      out = l->value[operand][byte];
    } else {
      out = smt_select(ctx, memory, address);
      for (size_t k = l->size; k > 0; k--) {
        SmtTerm hit = same_address(l, address, constant(l, STATE_BASE + k - 1));
        if (hit != smt_false(ctx)) {
          out = smt_ite(ctx, hit, l->initial[k - 1], out);
        }
      }
    }
  } else {
    out = smt_select(ctx, memory, address);
    l->undecided++;
  }
  if (l->read_count == l->read_cap) {
    size_t cap = l->read_cap ? l->read_cap * 2 : 256;
    ReadMemo *grown = realloc(l->reads, cap * sizeof(ReadMemo));
    if (!grown) {
      return out;
    }
    l->reads = grown;
    l->read_cap = cap;
  }
  l->reads[l->read_count].memory = memory;
  l->reads[l->read_count].address = address;
  l->reads[l->read_count].value = out;
  l->read_count++;
  return out;
}

static const char *nonlinear(SmtKind kind) {
  switch (kind) {
  case SMT_K_BVMUL:
    return "mul";
  case SMT_K_BVUDIV:
    return "udiv";
  case SMT_K_BVUREM:
    return "urem";
  case SMT_K_BVSDIV:
    return "sdiv";
  case SMT_K_BVSREM:
    return "srem";
  case SMT_K_BVSMOD:
    return "smod";
  default:
    return NULL;
  }
}

static SmtTerm apply_named(Lift *l, const char *name, unsigned n,
                           const SmtTerm *args, SmtSort range) {
  SmtSort domain[2];
  SmtFunc func;
  for (unsigned i = 0; i < n; i++) {
    domain[i] = smt_term_sort(l->ctx, args[i]);
  }
  func = smt_func_lookup(l->ctx, name);
  if (!func) {
    func = smt_func(l->ctx, name, n, domain, range);
  }
  return smt_apply(l->ctx, func, n, args);
}

static SmtTerm rebuild_with(Lift *l, SmtTerm t, SmtTerm (*each)(Lift *, SmtTerm)) {
  SmtCtx *ctx = l->ctx;
  unsigned n = smt_term_nargs(ctx, t);
  SmtTerm small[8];
  SmtTerm *args;
  SmtTerm out = t;
  int changed = 0;
  if (n == 0 || smt_sort_is_array(ctx, smt_term_sort(ctx, t))) {
    return t;
  }
  args = n <= 8 ? small : malloc(n * sizeof(SmtTerm));
  if (!args) {
    return t;
  }
  for (unsigned i = 0; i < n; i++) {
    args[i] = each(l, smt_term_arg(ctx, t, i));
    changed |= args[i] != smt_term_arg(ctx, t, i);
  }
  if (changed) {
    out = smt_term_rebuild(ctx, t, args);
  }
  if (args != small) {
    free(args);
  }
  return out;
}

static SmtTerm in_state(Lift *l, SmtTerm address, size_t width) {
  SmtTerm offset = smt_mk2(l->ctx, SMT_K_BVSUB, address, constant(l, STATE_BASE));
  if (width > l->size) {
    return smt_false(l->ctx);
  }
  return smt_mk2(l->ctx, SMT_K_BVULT, offset, constant(l, l->size - width + 1));
}

static SmtTerm flatten(Lift *l, SmtTerm t) {
  SmtCtx *ctx = l->ctx;
  SmtKind kind;
  unsigned n;
  SmtTerm out;
  if (t < l->memo_limit && l->memo[t]) {
    return l->memo[t] - 1u;
  }
  for (size_t i = 0; i < l->pins; i++) {
    if (t == l->pin_from[i]) {
      return l->pin_to[i];
    }
  }
  kind = smt_term_kind(ctx, t);
  n = smt_term_nargs(ctx, t);
  if (kind == SMT_K_SELECT) {
    out = read_memory(l, smt_term_arg(ctx, t, 0), flatten(l, smt_term_arg(ctx, t, 1)));
  } else if (kind == SMT_K_APPLY && n == 1 && smt_term_name(ctx, t) &&
             strncmp(smt_term_name(ctx, t), "invalid_address_", 16) == 0) {
    long width = strtol(smt_term_name(ctx, t) + 16, NULL, 10);
    out = smt_not(ctx, in_state(l, flatten(l, smt_term_arg(ctx, t, 0)),
                                width > 0 ? (size_t)width : 1));
  } else if (nonlinear(kind) && n == 2 &&
             !smt_term_is_const(ctx, smt_term_arg(ctx, t, 0)) &&
             !smt_term_is_const(ctx, smt_term_arg(ctx, t, 1))) {
    SmtTerm args[2];
    char name[48];
    args[0] = flatten(l, smt_term_arg(ctx, t, 0));
    args[1] = flatten(l, smt_term_arg(ctx, t, 1));
    snprintf(name, sizeof(name), "isa_%s_%u", nonlinear(kind),
             smt_sort_width(ctx, smt_term_sort(ctx, t)));
    out = apply_named(l, name, 2, args, smt_term_sort(ctx, t));
  } else {
    out = rebuild_with(l, t, flatten);
  }
  if (t < l->memo_limit) {
    l->memo[t] = out + 1u;
  }
  return out;
}

static int abstract_kind(SmtKind kind) {
  switch (kind) {
  case SMT_K_BVNOT:
  case SMT_K_BVNEG:
  case SMT_K_BVAND:
  case SMT_K_BVOR:
  case SMT_K_BVXOR:
  case SMT_K_BVADD:
  case SMT_K_BVSUB:
  case SMT_K_BVMUL:
  case SMT_K_BVUDIV:
  case SMT_K_BVUREM:
  case SMT_K_BVSDIV:
  case SMT_K_BVSREM:
  case SMT_K_BVSMOD:
  case SMT_K_BVSHL:
  case SMT_K_BVLSHR:
  case SMT_K_BVASHR:
  case SMT_K_BVULT:
  case SMT_K_BVULE:
  case SMT_K_BVSLT:
  case SMT_K_BVSLE:
    return 1;
  default:
    return 0;
  }
}

static int is_state_var(Lift *l, SmtTerm t) {
  for (size_t i = 0; i < l->var_count; i++) {
    if (l->vars[i] == t) {
      return 1;
    }
  }
  return 0;
}

static int tainted(Lift *l, SmtTerm t) {
  unsigned n;
  int out = 0;
  if (t < l->abs_limit && l->taint[t]) {
    return l->taint[t] - 1;
  }
  if (smt_term_kind(l->ctx, t) == SMT_K_VAR) {
    out = is_state_var(l, t);
  } else {
    n = smt_term_nargs(l->ctx, t);
    for (unsigned i = 0; i < n && !out; i++) {
      out = tainted(l, smt_term_arg(l->ctx, t, i));
    }
  }
  if (t < l->abs_limit) {
    l->taint[t] = (unsigned char)(out + 1);
  }
  return out;
}

static SmtTerm abstract(Lift *l, SmtTerm t) {
  SmtCtx *ctx = l->ctx;
  SmtKind kind;
  unsigned n;
  SmtTerm out;
  if (t < l->abs_limit && l->abs_memo[t]) {
    return l->abs_memo[t] - 1u;
  }
  if (!tainted(l, t)) {
    return t;
  }
  kind = smt_term_kind(ctx, t);
  n = smt_term_nargs(ctx, t);
  if (abstract_kind(kind) && n >= 1 && n <= 2 &&
      smt_sort_is_bv(ctx, smt_term_sort(ctx, smt_term_arg(ctx, t, 0)))) {
    SmtTerm args[2];
    SmtSort range = smt_term_sort(ctx, t);
    char name[64];
    for (unsigned i = 0; i < n; i++) {
      args[i] = abstract(l, smt_term_arg(ctx, t, i));
    }
    snprintf(name, sizeof(name), "abs%d_%u_%u_%u", (int)kind,
             smt_sort_width(ctx, smt_term_sort(ctx, args[0])),
             n > 1 ? smt_sort_width(ctx, smt_term_sort(ctx, args[1])) : 0u,
             smt_sort_is_bool(ctx, range) ? 0u : smt_sort_width(ctx, range));
    out = apply_named(l, name, n, args, range);
  } else if (kind == SMT_K_EQ && n == 2 &&
             smt_sort_is_bv(ctx, smt_term_sort(ctx, smt_term_arg(ctx, t, 0))) &&
             smt_sort_width(ctx, smt_term_sort(ctx, smt_term_arg(ctx, t, 0))) > 8) {
    SmtTerm args[2];
    char name[64];
    args[0] = abstract(l, smt_term_arg(ctx, t, 0));
    args[1] = abstract(l, smt_term_arg(ctx, t, 1));
    snprintf(name, sizeof(name), "abs_eq_%u",
             smt_sort_width(ctx, smt_term_sort(ctx, args[0])));
    out = apply_named(l, name, 2, args, smt_bool_sort(ctx));
  } else {
    out = rebuild_with(l, t, abstract);
  }
  if (t < l->abs_limit) {
    l->abs_memo[t] = out + 1u;
  }
  return out;
}

static void pin(Lift *l, SmtTerm t) {
  SmtTerm vars[MAX_PINS];
  unsigned count = smt_term_free_vars(l->ctx, t, vars, MAX_PINS);
  for (unsigned i = 0; i < count && i < MAX_PINS; i++) {
    const char *name = smt_term_name(l->ctx, vars[i]);
    int seen = 0;
    if (!name || !strstr(name, "frame:")) {
      continue;
    }
    for (size_t k = 0; k < l->pins; k++) {
      seen |= l->pin_from[k] == vars[i];
    }
    if (!seen && l->pins < MAX_PINS) {
      l->pin_from[l->pins] = vars[i];
      l->pin_to[l->pins] = constant(l, FRAME_BASE + (uint64_t)l->pins * 0x100000ull);
      l->pins++;
    }
  }
}

static void fact_pair(Facts *f, int a, int b) {
  if (f->count < MAX_FACTS) {
    f->a[f->count] = a;
    f->b[f->count] = b;
    f->value[f->count] = 0;
    f->count++;
  }
}

static void fact_value(Facts *f, int a, uint64_t value) {
  if (f->count < MAX_FACTS) {
    f->a[f->count] = a;
    f->b[f->count] = -1;
    f->value[f->count] = value;
    f->count++;
  }
}

static int known_apart(Lift *l, const Facts *f, SmtTerm x, SmtTerm y) {
  int ox = operand_index(l, x);
  int oy = operand_index(l, y);
  uint64_t v;
  if (ox < 0 && oy < 0) {
    return 0;
  }
  if (ox < 0) {
    int swap = ox;
    SmtTerm t = x;
    ox = oy;
    oy = swap;
    x = y;
    y = t;
  }
  for (size_t i = 0; i < f->count; i++) {
    if (oy >= 0 && f->b[i] >= 0 &&
        ((f->a[i] == ox && f->b[i] == oy) || (f->a[i] == oy && f->b[i] == ox))) {
      return 1;
    }
    if (oy < 0 && f->b[i] < 0 && f->a[i] == ox && const_value(l, y, &v) &&
        v == f->value[i]) {
      return 1;
    }
  }
  return 0;
}

static SmtTerm settle(Lift *l, const Facts *f, SmtTerm t, SmtTerm *memo,
                      uint32_t limit) {
  SmtCtx *ctx = l->ctx;
  unsigned n;
  SmtTerm out = t;
  if (t < limit && memo[t]) {
    return memo[t] - 1u;
  }
  n = smt_term_nargs(ctx, t);
  if (smt_term_kind(ctx, t) == SMT_K_EQ && n == 2 &&
      known_apart(l, f, smt_term_arg(ctx, t, 0), smt_term_arg(ctx, t, 1))) {
    out = smt_false(ctx);
  } else if (n > 0) {
    SmtTerm small[8];
    SmtTerm *args = n <= 8 ? small : malloc(n * sizeof(SmtTerm));
    int changed = 0;
    if (args) {
      for (unsigned i = 0; i < n; i++) {
        args[i] = settle(l, f, smt_term_arg(ctx, t, i), memo, limit);
        changed |= args[i] != smt_term_arg(ctx, t, i);
      }
      if (changed) {
        out = smt_term_rebuild(ctx, t, args);
      }
      if (args != small) {
        free(args);
      }
    }
  }
  if (t < limit) {
    memo[t] = out + 1u;
  }
  return out;
}

static SmtResult check(Lift *l, SmtTerm formula) {
  SmtSolver *solver = smt_solver_new(l->ctx);
  SmtResult result;
  smt_solver_set_conflict_limit(solver, EFFECT_CONFLICTS);
  smt_solver_assert(solver, formula);
  result = smt_solver_check(solver);
  smt_solver_free(solver);
  if (result == SMT_UNKNOWN) {
    l->undecided++;
  }
  return result;
}

static SmtResult settled_check(Lift *l, const Facts *f, SmtTerm formula) {
  SmtCtx *ctx = l->ctx;
  SmtTerm settled = formula;
  SmtTerm known = smt_true(ctx);
  if (f->count) {
    uint32_t limit = smt_ctx_term_count(ctx);
    SmtTerm *memo = calloc(limit ? limit : 1u, sizeof(SmtTerm));
    if (memo) {
      settled = settle(l, f, formula, memo, limit);
      free(memo);
    }
  }
  if (settled == smt_false(ctx)) {
    return SMT_UNSAT;
  }
  for (size_t i = 0; i < f->count; i++) {
    SmtTerm other = f->b[i] >= 0 ? l->ops[f->b[i]] : constant(l, f->value[i]);
    known = smt_and(ctx, known, smt_not(ctx, smt_eq(ctx, l->ops[f->a[i]], other)));
  }
  return check(l, smt_and(ctx, known, settled));
}

static int possible(Lift *l, const Facts *f, SmtTerm formula, int split) {
  const IsaOperand *op;
  uint64_t count;
  if (split < 0 || !l->narrow[split]) {
    return settled_check(l, f, formula) != SMT_UNSAT;
  }
  op = &l->insn->operands[split];
  count = op->kind == ISA_OPERAND_REG
              ? (uint64_t)l->desc->classes[op->reg_class].count
              : (uint64_t)l->desc->named[op->named].count;
  for (uint64_t e = 0; e < count; e++) {
    SmtTerm param = l->narrow[split];
    SmtTerm value = smt_bv_u64(l->ctx, l->narrow_bits[split], e);
    Facts g;
    int contradiction = 0;
    g.count = 0;
    for (size_t i = 0; i < f->count; i++) {
      if (f->b[i] < 0) {
        if (f->a[i] == split) {
          contradiction |= f->value[i] == e;
        } else {
          fact_value(&g, f->a[i], f->value[i]);
        }
      } else if (f->a[i] == split) {
        fact_value(&g, f->b[i], e);
      } else if (f->b[i] == split) {
        fact_value(&g, f->a[i], e);
      } else {
        fact_pair(&g, f->a[i], f->b[i]);
      }
    }
    if (contradiction) {
      continue;
    }
    if (settled_check(l, &g, smt_subst(l->ctx, formula, 1, &param, &value)) !=
        SMT_UNSAT) {
      return 1;
    }
  }
  return 0;
}

static SmtTerm ok(Lift *l) {
  return smt_and(l->ctx, smt_and(l->ctx, l->assume, l->alias),
                 smt_not(l->ctx, l->base.trap));
}

static void replay(Lift *l, const Outcome *from, const SmtTerm *values,
                   Outcome *out) {
  SmtCtx *ctx = l->ctx;
  unsigned n = (unsigned)l->var_count;
  for (size_t k = 0; k < l->size; k++) {
    out->bytes[k] = smt_subst(ctx, from->bytes[k], n, l->vars, values);
  }
  for (size_t o = 0; o < l->insn->operand_count; o++) {
    for (size_t j = 0; j < l->esize[o]; j++) {
      out->operand[o][j] = smt_subst(ctx, from->operand[o][j], n, l->vars, values);
    }
  }
  out->trap = smt_subst(ctx, from->trap, n, l->vars, values);
  for (size_t c = 0; c < l->call_count; c++) {
    out->reach[c] = smt_subst(ctx, from->reach[c], n, l->vars, values);
    out->arg_count[c] = from->arg_count[c];
    for (size_t a = 0; a < from->arg_count[c]; a++) {
      out->args[c][a] = smt_subst(ctx, from->args[c][a], n, l->vars, values);
    }
  }
}

typedef struct {
  int is_field;
  size_t cls;
  SmtTerm index;
  size_t field;
} Target;

static SmtTerm index_is(Lift *l, SmtTerm index, SmtTerm other) {
  uint64_t a;
  uint64_t b;
  if (index == other) {
    return smt_true(l->ctx);
  }
  if (const_value(l, index, &a) && const_value(l, other, &b)) {
    return a == b ? smt_true(l->ctx) : smt_false(l->ctx);
  }
  if (const_value(l, other, &b)) {
    return atom_is(l, index, b);
  }
  if (const_value(l, index, &a)) {
    return atom_is(l, other, a);
  }
  return smt_eq(l->ctx, index, other);
}

static SmtTerm unit_probed(Lift *l, const Target *t, int is_operand, size_t which,
                           size_t cls) {
  if (t->is_field) {
    return smt_false(l->ctx);
  }
  if (cls != t->cls) {
    return smt_false(l->ctx);
  }
  return index_is(l, t->index,
                  is_operand ? l->ops[which] : constant(l, (uint64_t)which));
}

static size_t gather_units(Lift *l, const Target *t, const Outcome *a,
                           const Outcome *b, const SmtTerm *values, Unit *units,
                           unsigned char *covered) {
  const IsaDesc *d = l->desc;
  size_t count = 0;
  size_t vi = l->size;
  memset(covered, 0, l->size);
  for (size_t o = 0; o < l->insn->operand_count; o++) {
    Unit *u;
    if (!l->esize[o]) {
      continue;
    }
    u = &units[count++];
    u->width = l->esize[o];
    for (size_t j = 0; j < u->width; j++) {
      u->run1[j] = a->operand[o][j];
      u->run2[j] = b ? b->operand[o][j] : a->operand[o][j];
      u->init1[j] = l->value[o][j];
      u->init2[j] = values ? values[vi + j] : l->value[o][j];
    }
    vi += l->esize[o];
    u->probed = unit_probed(l, t, 1, o, (size_t)l->insn->operands[o].reg_class);
  }
  for (size_t c = 0; c < d->class_count; c++) {
    size_t esize = (size_t)d->classes[c].element_bits / 8;
    for (int e = 0; e < d->classes[c].count && count < MAX_UNITS; e++) {
      Unit *u = &units[count++];
      size_t first = d->class_offset[c] + (size_t)e * esize;
      u->width = esize;
      for (size_t j = 0; j < esize; j++) {
        u->run1[j] = a->bytes[first + j];
        u->run2[j] = b ? b->bytes[first + j] : a->bytes[first + j];
        u->init1[j] = l->initial[first + j];
        u->init2[j] = values ? values[first + j] : l->initial[first + j];
        covered[first + j] = 1;
      }
      u->probed = unit_probed(l, t, 0, (size_t)e, c);
    }
  }
  for (size_t f = 0; f < d->field_count && count < MAX_UNITS; f++) {
    size_t first = d->field_offset[f];
    size_t width = d->field_size[f];
    for (size_t part = 0; part < width; part += MAX_ELEMENT) {
      Unit *u = &units[count++];
      u->width = width - part < MAX_ELEMENT ? width - part : MAX_ELEMENT;
      for (size_t j = 0; j < u->width; j++) {
        size_t k = first + part + j;
        u->run1[j] = a->bytes[k];
        u->run2[j] = b ? b->bytes[k] : a->bytes[k];
        u->init1[j] = l->initial[k];
        u->init2[j] = values ? values[k] : l->initial[k];
        covered[k] = 1;
      }
      u->probed = t->is_field && t->field == f ? smt_true(l->ctx)
                                               : smt_false(l->ctx);
    }
  }
  return count;
}

static int written(Lift *l, const Target *t, const Facts *f, int split) {
  SmtCtx *ctx = l->ctx;
  Unit units[MAX_UNITS];
  unsigned char *covered = malloc(l->size ? l->size : 1u);
  SmtTerm any = smt_false(ctx);
  size_t count;
  if (!covered) {
    return 1;
  }
  count = gather_units(l, t, &l->base, NULL, NULL, units, covered);
  for (size_t u = 0; u < count; u++) {
    SmtTerm changed = smt_false(ctx);
    if (units[u].probed == smt_false(ctx)) {
      continue;
    }
    for (size_t j = 0; j < units[u].width; j++) {
      changed = smt_or(ctx, changed,
                       smt_not(ctx, smt_eq(ctx, units[u].run1[j], units[u].init1[j])));
    }
    any = smt_or(ctx, any, smt_and(ctx, units[u].probed, changed));
  }
  free(covered);
  return possible(l, f, smt_and(ctx, ok(l), any), split);
}

static SmtTerm calls_differ(Lift *l, const Outcome *a, const Outcome *b) {
  SmtCtx *ctx = l->ctx;
  SmtTerm out = smt_false(ctx);
  for (size_t c = 0; c < l->call_count; c++) {
    SmtTerm args = smt_false(ctx);
    for (size_t i = 0; i < a->arg_count[c]; i++) {
      args = smt_or(ctx, args, smt_not(ctx, smt_eq(ctx, a->args[c][i], b->args[c][i])));
    }
    out = smt_or(ctx, out, smt_not(ctx, smt_iff(ctx, a->reach[c], b->reach[c])));
    out = smt_or(ctx, out, smt_and(ctx, a->reach[c], args));
  }
  return out;
}

static int probe_values(Lift *l, const Target *t, SmtTerm *values,
                        const char *tag) {
  SmtCtx *ctx = l->ctx;
  SmtTerm fresh[MAX_ELEMENT];
  size_t width;
  size_t vi = l->size;
  const IsaDesc *d = l->desc;
  for (size_t i = 0; i < l->var_count; i++) {
    values[i] = l->vars[i];
  }
  if (t->is_field) {
    for (size_t j = 0; j < d->field_size[t->field]; j++) {
      values[d->field_offset[t->field] + j] = smt_fresh(ctx, tag, smt_bv_sort(ctx, 8));
    }
    return 1;
  }
  width = (size_t)d->classes[t->cls].element_bits / 8;
  for (size_t j = 0; j < width; j++) {
    fresh[j] = smt_fresh(ctx, tag, smt_bv_sort(ctx, 8));
  }
  for (int e = 0; e < d->classes[t->cls].count; e++) {
    SmtTerm hit = index_is(l, t->index, constant(l, (uint64_t)e));
    size_t first = d->class_offset[t->cls] + (size_t)e * width;
    if (hit == smt_false(ctx)) {
      continue;
    }
    for (size_t j = 0; j < width; j++) {
      values[first + j] = smt_ite(ctx, hit, fresh[j], l->initial[first + j]);
    }
  }
  for (size_t o = 0; o < l->insn->operand_count; o++) {
    if (!l->esize[o]) {
      continue;
    }
    if ((size_t)l->insn->operands[o].reg_class == t->cls) {
      SmtTerm hit = index_is(l, t->index, l->ops[o]);
      if (hit != smt_false(ctx)) {
        for (size_t j = 0; j < l->esize[o]; j++) {
          values[vi + j] = smt_ite(ctx, hit, fresh[j], l->value[o][j]);
        }
      }
    }
    vi += l->esize[o];
  }
  return 1;
}

static int used(Lift *l, const Target *t, const Facts *f, int split) {
  SmtCtx *ctx = l->ctx;
  SmtTerm *values = malloc(l->var_count * sizeof(SmtTerm));
  unsigned char *covered = malloc(l->size ? l->size : 1u);
  Unit units[MAX_UNITS];
  Outcome other;
  SmtTerm differs;
  size_t count;
  int result;
  other.bytes = malloc(l->size * sizeof(SmtTerm));
  if (!values || !covered || !other.bytes) {
    free(values);
    free(covered);
    free(other.bytes);
    return 1;
  }
  probe_values(l, t, values, "probe");
  replay(l, &l->abs, values, &other);
  count = gather_units(l, t, &l->abs, &other, values, units, covered);
  differs = smt_or(ctx, smt_not(ctx, smt_iff(ctx, l->abs.trap, other.trap)),
                   calls_differ(l, &l->abs, &other));
  for (size_t k = 0; k < l->size; k++) {
    if (!covered[k]) {
      differs = smt_or(ctx, differs,
                       smt_not(ctx, smt_eq(ctx, l->abs.bytes[k], other.bytes[k])));
    }
  }
  for (size_t u = 0; u < count; u++) {
    SmtTerm apart = smt_false(ctx);
    SmtTerm passes = smt_true(ctx);
    for (size_t j = 0; j < units[u].width; j++) {
      apart = smt_or(ctx, apart, smt_not(ctx, smt_eq(ctx, units[u].run1[j],
                                                     units[u].run2[j])));
      passes = smt_and(ctx, passes,
                       smt_and(ctx, smt_eq(ctx, units[u].run1[j], units[u].init1[j]),
                               smt_eq(ctx, units[u].run2[j], units[u].init2[j])));
    }
    differs = smt_or(ctx, differs,
                     smt_ite(ctx, units[u].probed,
                             smt_and(ctx, apart, smt_not(ctx, passes)), apart));
  }
  result = possible(l, f, smt_and(ctx, ok(l), differs), split);
  free(values);
  free(covered);
  free(other.bytes);
  return result;
}

static int conditional_pc(Lift *l) {
  SmtCtx *ctx = l->ctx;
  Target pc;
  SmtTerm *one = malloc(l->var_count * sizeof(SmtTerm));
  SmtTerm *two = malloc(l->var_count * sizeof(SmtTerm));
  size_t first = l->desc->field_offset[l->desc->pc_index];
  size_t width = l->desc->field_size[l->desc->pc_index];
  Outcome a;
  Outcome b;
  SmtTerm apart = smt_false(ctx);
  SmtTerm stays = smt_true(ctx);
  Facts none;
  int result;
  a.bytes = malloc(l->size * sizeof(SmtTerm));
  b.bytes = malloc(l->size * sizeof(SmtTerm));
  if (!one || !two || !a.bytes || !b.bytes) {
    free(one);
    free(two);
    free(a.bytes);
    free(b.bytes);
    return 1;
  }
  memset(&pc, 0, sizeof(pc));
  pc.is_field = 1;
  pc.field = (size_t)l->desc->pc_index;
  probe_values(l, &pc, one, "pc_a");
  probe_values(l, &pc, two, "pc_b");
  replay(l, &l->abs, one, &a);
  replay(l, &l->abs, two, &b);
  for (size_t k = first; k < first + width; k++) {
    apart = smt_or(ctx, apart, smt_not(ctx, smt_eq(ctx, one[k], two[k])));
    stays = smt_and(ctx, stays, smt_and(ctx, smt_eq(ctx, a.bytes[k], one[k]),
                                        smt_eq(ctx, b.bytes[k], two[k])));
  }
  none.count = 0;
  result = possible(
      l, &none,
      smt_and(ctx,
              smt_and(ctx, smt_and(ctx, l->assume, l->alias),
                      smt_and(ctx, smt_not(ctx, a.trap), smt_not(ctx, b.trap))),
              smt_and(ctx, apart, stays)),
      -1);
  free(one);
  free(two);
  free(a.bytes);
  free(b.bytes);
  return result;
}

static int calls_named(Lift *l, const char *prefix) {
  SmtTerm any = smt_false(l->ctx);
  Facts none;
  int seen = 0;
  for (size_t c = 0; c < l->call_count; c++) {
    if (strncmp(l->callee[c], prefix, strlen(prefix)) == 0) {
      any = smt_or(l->ctx, any, l->base.reach[c]);
      seen = 1;
    }
  }
  none.count = 0;
  return seen && possible(l, &none,
                          smt_and(l->ctx, smt_and(l->ctx, l->assume, l->alias), any),
                          -1);
}

static SmtTerm operand_domain(Lift *l, const IsaOperand *op, SmtTerm v) {
  SmtCtx *ctx = l->ctx;
  if (op->kind == ISA_OPERAND_REG || op->kind == ISA_OPERAND_NAMED) {
    int count = op->kind == ISA_OPERAND_REG ? l->desc->classes[op->reg_class].count
                                            : l->desc->named[op->named].count;
    return smt_mk2(ctx, SMT_K_BVULT, v, constant(l, (uint64_t)count));
  }
  if (op->kind == ISA_OPERAND_IMM) {
    if (op->is_signed) {
      return smt_and(ctx,
                     smt_mk2(ctx, SMT_K_BVSLE, smt_bv_i64(ctx, 64, isa_operand_min(op)), v),
                     smt_mk2(ctx, SMT_K_BVSLE, v, smt_bv_i64(ctx, 64, isa_operand_max(op))));
    }
    if (op->value_bits >= 64) {
      return smt_true(ctx);
    }
    return smt_mk2(ctx, SMT_K_BVULE, v, constant(l, (uint64_t)isa_operand_max(op)));
  }
  return smt_true(ctx);
}

static int opaque_call(void *context, const char *function) {
  (void)context;
  return function && (strncmp(function, "Memory_", 7) == 0 ||
                      strncmp(function, "isa_", 4) == 0);
}

static int fail_at(IsaError *error, const IsaInsn *insn, const char *code,
                   const char *message) {
  snprintf(error->message, sizeof(error->message), "%s", message);
  error->where = insn->location;
  snprintf(error->code, sizeof(error->code), "%s", code);
  return 0;
}

static SmtTerm operand_address(Lift *l, size_t o, size_t byte) {
  const IsaOperand *op = &l->insn->operands[o];
  return smt_mk2(l->ctx, SMT_K_BVADD,
                 constant(l, STATE_BASE + l->desc->class_offset[op->reg_class] + byte),
                 smt_mk2(l->ctx, SMT_K_BVMUL, l->ops[o], constant(l, l->esize[o])));
}

static void build_alias(Lift *l) {
  SmtCtx *ctx = l->ctx;
  const IsaInsn *insn = l->insn;
  l->alias = smt_true(ctx);
  for (size_t o = 0; o < insn->operand_count; o++) {
    const IsaOperand *op = &insn->operands[o];
    size_t first;
    if (!l->esize[o]) {
      continue;
    }
    for (size_t p = o + 1; p < insn->operand_count; p++) {
      SmtTerm same = smt_true(ctx);
      if (!l->esize[p] || insn->operands[p].reg_class != op->reg_class) {
        continue;
      }
      for (size_t j = 0; j < l->esize[o]; j++) {
        same = smt_and(ctx, same, smt_eq(ctx, l->value[o][j], l->value[p][j]));
      }
      l->alias = smt_and(ctx, l->alias,
                         smt_implies(ctx, smt_eq(ctx, l->ops[o], l->ops[p]), same));
    }
    first = l->desc->class_offset[op->reg_class];
    for (int e = 0; e < l->desc->classes[op->reg_class].count; e++) {
      SmtTerm same = smt_true(ctx);
      for (size_t j = 0; j < l->esize[o]; j++) {
        same = smt_and(ctx, same,
                       smt_eq(ctx, l->value[o][j],
                              l->initial[first + (size_t)e * l->esize[o] + j]));
      }
      l->alias = smt_and(ctx, l->alias,
                         smt_implies(ctx, atom_is(l, l->ops[o], (uint64_t)e), same));
    }
  }
}

static int encode_semantics(Lift *l, IRProgram *program, IRSmtFrame *frame,
                            IRSmtOutcome *outcome, IsaError *error) {
  IRFunction *fn = ir_program_find_function(program, l->insn->function);
  char message[400];
  if (!fn || fn->parameter_count != l->insn->operand_count + 1) {
    snprintf(message, sizeof(message), "the semantics of '%s' were not lowered",
             l->insn->name);
    return fail_at(error, l->insn, "N0111", message);
  }
  ir_smt_frame_init(frame, l->ctx, fn, program);
  frame->opaque = opaque_call;
  memset(outcome, 0, sizeof(*outcome));
  if (!ir_smt_encode(frame, fn, fn->instructions, fn->instruction_count, outcome)) {
    snprintf(message, sizeof(message), "the solver cannot read what '%s' does: %s",
             l->insn->name,
             outcome->why[0] ? outcome->why
                             : "its semantics use something the encoder does not "
                               "model");
    return fail_at(error, l->insn, "N0111", message);
  }
  if (frame->call_count > MAX_CALLS) {
    snprintf(message, sizeof(message),
             "the solver cannot read what '%s' does: it makes more than %d calls",
             l->insn->name, MAX_CALLS);
    return fail_at(error, l->insn, "N0111", message);
  }
  return 1;
}

static int bind_operands(Lift *l, const IRSmtFrame *frame, IsaError *error) {
  SmtCtx *ctx = l->ctx;
  l->pin_from[0] = frame->params[0];
  l->pin_to[0] = constant(l, STATE_BASE);
  l->pins = 1;
  for (size_t o = 0; o < l->insn->operand_count; o++) {
    const IsaOperand *op = &l->insn->operands[o];
    l->ops[o] = frame->params[o + 1];
    if (op->kind == ISA_OPERAND_REG || op->kind == ISA_OPERAND_NAMED) {
      uint64_t count = op->kind == ISA_OPERAND_REG
                           ? (uint64_t)l->desc->classes[op->reg_class].count
                           : (uint64_t)l->desc->named[op->named].count;
      unsigned bits = 1;
      char name[ISA_NAME + 8];
      while (bits < 63 && (1ull << bits) < count) {
        bits++;
      }
      snprintf(name, sizeof(name), "index_%s", op->name);
      l->narrow_bits[o] = bits;
      l->narrow[o] = smt_var(ctx, name, smt_bv_sort(ctx, bits));
      l->ops[o] = smt_zext(ctx, l->narrow[o], 64 - bits);
      if (l->pins < MAX_PINS) {
        l->pin_from[l->pins] = frame->params[o + 1];
        l->pin_to[l->pins] = l->ops[o];
        l->pins++;
      }
    }
    l->esize[o] = is_register(op)
                      ? (size_t)l->desc->classes[op->reg_class].element_bits / 8
                      : 0;
    if (l->esize[o] > MAX_ELEMENT) {
      return fail_at(error, l->insn, "N0111",
                     "a register wider than 64 bits is not something the effects "
                     "check can follow");
    }
  }
  return 1;
}

static int abstract_results(Lift *l, IsaError *error) {
  SmtCtx *ctx = l->ctx;
  l->abs_limit = smt_ctx_term_count(ctx);
  l->abs_memo = calloc(l->abs_limit ? l->abs_limit : 1u, sizeof(SmtTerm));
  l->taint = calloc(l->abs_limit ? l->abs_limit : 1u, 1);
  l->abs.bytes = calloc(l->size ? l->size : 1u, sizeof(SmtTerm));
  if (!l->abs_memo || !l->taint || !l->abs.bytes) {
    return fail_at(error, l->insn, "N0111", "out of memory");
  }
  for (size_t k = 0; k < l->size; k++) {
    l->abs.bytes[k] = abstract(l, l->base.bytes[k]);
  }
  for (size_t o = 0; o < l->insn->operand_count; o++) {
    for (size_t j = 0; j < l->esize[o]; j++) {
      l->abs.operand[o][j] = abstract(l, l->base.operand[o][j]);
    }
  }
  l->abs.trap = abstract(l, l->base.trap);
  for (size_t c = 0; c < l->call_count; c++) {
    l->abs.reach[c] = abstract(l, l->base.reach[c]);
    l->abs.arg_count[c] = l->base.arg_count[c];
    for (size_t a = 0; a < l->base.arg_count[c]; a++) {
      l->abs.args[c][a] = abstract(l, l->base.args[c][a]);
    }
  }
  return 1;
}

static int lift(Lift *l, IRProgram *program, IRSmtFrame *frame,
                IRSmtOutcome *outcome, IsaError *error) {
  SmtCtx *ctx = l->ctx;
  size_t vi;
  if (!encode_semantics(l, program, frame, outcome, error)) {
    return 0;
  }
  for (size_t s = 0; s < frame->shared_count; s++) {
    if (strcmp(frame->shared[s].name, "memory:") == 0) {
      l->m0 = frame->shared[s].term;
    }
  }
  if (!l->m0) {
    l->m0 = smt_var(ctx, "memory:", smt_term_sort(ctx, outcome->memory));
  }
  if (!bind_operands(l, frame, error)) {
    return 0;
  }
  pin(l, outcome->memory);
  pin(l, outcome->trap);
  for (size_t c = 0; c < frame->call_count; c++) {
    pin(l, frame->calls[c].reach);
    for (size_t a = 0; a < frame->calls[c].arg_count; a++) {
      pin(l, frame->calls[c].args[a]);
    }
  }
  l->memo_limit = smt_ctx_term_count(ctx);
  l->memo = calloc(l->memo_limit ? l->memo_limit : 1u, sizeof(SmtTerm));
  l->initial = calloc(l->size ? l->size : 1u, sizeof(SmtTerm));
  l->base.bytes = calloc(l->size ? l->size : 1u, sizeof(SmtTerm));
  l->vars = calloc(l->size + ISA_MAX_OPERANDS * MAX_ELEMENT, sizeof(SmtTerm));
  if (!l->memo || !l->initial || !l->base.bytes || !l->vars) {
    return fail_at(error, l->insn, "N0111", "out of memory");
  }
  for (size_t k = 0; k < l->size; k++) {
    char name[32];
    snprintf(name, sizeof(name), "state%zu", k);
    l->initial[k] = smt_var(ctx, name, smt_bv_sort(ctx, 8));
    l->vars[k] = l->initial[k];
  }
  vi = l->size;
  for (size_t o = 0; o < l->insn->operand_count; o++) {
    for (size_t j = 0; j < l->esize[o]; j++) {
      char name[48];
      snprintf(name, sizeof(name), "%s%zu", l->insn->operands[o].name, j);
      l->value[o][j] = smt_var(ctx, name, smt_bv_sort(ctx, 8));
      l->vars[vi++] = l->value[o][j];
    }
  }
  l->var_count = vi;
  for (size_t k = 0; k < l->size; k++) {
    l->base.bytes[k] = read_memory(l, outcome->memory, constant(l, STATE_BASE + k));
  }
  for (size_t o = 0; o < l->insn->operand_count; o++) {
    for (size_t j = 0; j < l->esize[o]; j++) {
      l->base.operand[o][j] = read_memory(l, outcome->memory, operand_address(l, o, j));
    }
  }
  l->base.trap = flatten(l, outcome->trap);
  l->call_count = frame->call_count;
  for (size_t c = 0; c < frame->call_count; c++) {
    l->callee[c] = frame->calls[c].callee;
    l->base.reach[c] = flatten(l, frame->calls[c].reach);
    l->base.arg_count[c] = frame->calls[c].arg_count;
    for (size_t a = 0; a < frame->calls[c].arg_count; a++) {
      l->base.args[c][a] = flatten(l, frame->calls[c].args[a]);
    }
  }
  build_alias(l);
  return abstract_results(l, error);
}

static void operand_facts(Lift *l, size_t cls, uint64_t e, Facts *f) {
  f->count = 0;
  for (size_t o = 0; o < l->insn->operand_count; o++) {
    const IsaOperand *op = &l->insn->operands[o];
    if (is_register(op) && (size_t)op->reg_class == cls) {
      fact_value(f, (int)o, e);
    }
  }
}

static void implicit_class(Lift *l, size_t cls, IsaEffects *fx) {
  const IsaRegClass *rc = &l->desc->classes[cls];
  Facts f;
  Target t;
  memset(&t, 0, sizeof(t));
  t.cls = cls;
  for (int e = 0; e < rc->count; e++) {
    t.index = constant(l, (uint64_t)e);
    operand_facts(l, cls, (uint64_t)e, &f);
    if (written(l, &t, &f, -1)) {
      fx->implicit_defs[cls] |= 1ull << e;
    }
  }
  for (int e = 0; e < rc->count; e++) {
    t.index = constant(l, (uint64_t)e);
    operand_facts(l, cls, (uint64_t)e, &f);
    if (used(l, &t, &f, -1)) {
      fx->implicit_uses[cls] |= 1ull << e;
    }
  }
}

static int analyze(IsaDesc *d, IRProgram *program, IsaInsn *insn,
                   IsaError *error) {
  Lift l;
  IRSmtFrame frame;
  IRSmtOutcome outcome;
  IsaEffects *fx = &insn->effects;
  int ok_lift;
  memset(fx, 0, sizeof(*fx));
  memset(&l, 0, sizeof(l));
  memset(&frame, 0, sizeof(frame));
  l.ctx = smt_ctx_new();
  l.desc = d;
  l.insn = insn;
  l.size = d->state_size;
  ok_lift = lift(&l, program, &frame, &outcome, error);
  if (ok_lift) {
    SmtCtx *ctx = l.ctx;
    Facts none;
    none.count = 0;
    l.assume = smt_true(ctx);
    for (size_t o = 0; o < insn->operand_count; o++) {
      l.assume = smt_and(ctx, l.assume, operand_domain(&l, &insn->operands[o], l.ops[o]));
    }
    fx->can_trap = possible(&l, &none,
                            smt_and(ctx, smt_and(ctx, l.assume, l.alias), l.base.trap),
                            -1);
    for (size_t c = 0; c < d->class_count; c++) {
      implicit_class(&l, c, fx);
    }
    for (size_t o = 0; o < insn->operand_count; o++) {
      const IsaOperand *op = &insn->operands[o];
      Facts defined;
      Facts reads;
      Target t;
      if (!is_register(op)) {
        continue;
      }
      defined.count = 0;
      for (size_t j = 0; j < insn->operand_count; j++) {
        if (j != o && is_register(&insn->operands[j]) &&
            insn->operands[j].reg_class == op->reg_class) {
          fact_pair(&defined, (int)o, (int)j);
        }
      }
      reads = defined;
      for (int e = 0; e < d->classes[op->reg_class].count; e++) {
        if ((fx->implicit_defs[op->reg_class] >> e) & 1) {
          fact_value(&defined, (int)o, (uint64_t)e);
        }
        if ((fx->implicit_uses[op->reg_class] >> e) & 1) {
          fact_value(&reads, (int)o, (uint64_t)e);
        }
      }
      memset(&t, 0, sizeof(t));
      t.cls = (size_t)op->reg_class;
      t.index = l.ops[o];
      if (written(&l, &t, &defined, (int)o)) {
        fx->operand_defs |= 1u << o;
      }
      if (used(&l, &t, &reads, (int)o)) {
        fx->operand_uses |= 1u << o;
      }
    }
    for (size_t f = 0; f < d->field_count; f++) {
      Target t;
      memset(&t, 0, sizeof(t));
      t.is_field = 1;
      t.field = f;
      if (written(&l, &t, &none, -1)) {
        fx->field_defs |= 1u << f;
      }
      if (used(&l, &t, &none, -1)) {
        fx->field_uses |= 1u << f;
      }
    }
    fx->branches = (fx->field_defs >> d->pc_index) & 1;
    fx->conditional = fx->branches && conditional_pc(&l);
    fx->loads = calls_named(&l, "Memory_load");
    fx->stores = calls_named(&l, "Memory_store");
    fx->halts = calls_named(&l, "isa_halt");
    fx->traps = calls_named(&l, "isa_trap") || calls_named(&l, "isa_fault");
    fx->undecided = l.undecided;
    fx->known = 1;
  }
  free(l.abs_memo);
  free(l.taint);
  free(l.abs.bytes);
  free(l.memo);
  free(l.reads);
  free(l.initial);
  free(l.vars);
  free(l.base.bytes);
  if (frame.ctx) {
    ir_smt_frame_free(&frame);
  }
  smt_ctx_free(l.ctx);
  if (!ok_lift) {
    return 0;
  }
  if (fx->can_trap) {
    char message[300];
    snprintf(message, sizeof(message),
             "'%s' can trap inside its own semantics for some operands, and an "
             "instruction's meaning has to be defined for every encoding",
             insn->name);
    return fail_at(error, insn, "N0112", message);
  }
  return 1;
}

static int layout(IsaDesc *d, IRProgram *program, IsaError *error) {
  const MtlcType *state = ir_program_lookup_type(program, d->state);
  d->field_count = 0;
  d->pc_index = -1;
  if (!state || state->kind != MTLC_TYPE_STRUCT) {
    snprintf(error->message, sizeof(error->message),
             "the layout of '%s' is not known", d->state);
    snprintf(error->code, sizeof(error->code), "N0111");
    return 0;
  }
  d->state_size = state->size;
  for (size_t i = 0; i < state->field_count; i++) {
    const char *name = state->field_names[i];
    size_t size = state->field_types[i] ? state->field_types[i]->size : 0;
    int is_class = 0;
    if (!name || strcmp(name, d->memory_field) == 0) {
      continue;
    }
    for (size_t c = 0; c < d->class_count; c++) {
      if (strcmp(d->classes[c].field, name) == 0) {
        d->class_offset[c] = state->field_offsets[i];
        is_class = 1;
      }
    }
    if (is_class) {
      continue;
    }
    if (d->field_count >= ISA_MAX_FIELDS || size == 0 || size > 64) {
      snprintf(error->message, sizeof(error->message),
               "'%s.%s' is not a field the effects check can follow; state "
               "fields other than register classes are at most 64 bytes, and "
               "a state has at most %d of them",
               d->state, name, ISA_MAX_FIELDS);
      snprintf(error->code, sizeof(error->code), "N0111");
      return 0;
    }
    snprintf(d->fields[d->field_count], ISA_NAME, "%s", name);
    d->field_offset[d->field_count] = state->field_offsets[i];
    d->field_size[d->field_count] = size;
    if (strcmp(name, d->pc_field) == 0) {
      d->pc_index = (int)d->field_count;
    }
    d->field_count++;
  }
  if (d->pc_index < 0) {
    snprintf(error->message, sizeof(error->message),
             "'%s' has no program counter field '%s'", d->state, d->pc_field);
    snprintf(error->code, sizeof(error->code), "N0111");
    return 0;
  }
  return 1;
}

static int any_insn(const IsaDesc *d, int (*want)(const IsaInsn *)) {
  for (size_t i = 0; i < d->insn_count; i++) {
    if (want(&d->insns[i])) {
      return 1;
    }
  }
  return 0;
}

static int is_load(const IsaInsn *i) { return i->effects.loads; }
static int is_store(const IsaInsn *i) { return i->effects.stores; }
static int is_conditional(const IsaInsn *i) { return i->effects.conditional; }

static int is_jump(const IsaInsn *i) {
  if (!i->effects.branches || i->effects.conditional) {
    return 0;
  }
  for (size_t o = 0; o < i->operand_count; o++) {
    if (i->operands[o].kind == ISA_OPERAND_PCREL ||
        i->operands[o].kind == ISA_OPERAND_IMM) {
      return 1;
    }
  }
  return 0;
}

static int is_indirect(const IsaInsn *i) {
  if (!i->effects.branches) {
    return 0;
  }
  for (size_t o = 0; o < i->operand_count; o++) {
    if (((i->effects.operand_uses >> o) & 1) &&
        i->operands[o].kind == ISA_OPERAND_REG) {
      return 1;
    }
  }
  return i->effects.loads;
}

int isa_effects(IsaDesc *d, IRProgram *program, IsaError *error) {
  static const struct {
    int (*want)(const IsaInsn *);
    const char *what;
  } minimum[] = {
      {is_load, "loads from memory"},
      {is_store, "stores to memory"},
      {is_conditional, "branches on a condition"},
      {is_jump, "jumps to an address it encodes"},
      {is_indirect, "jumps to an address held in a register or in memory"},
  };
  memset(error, 0, sizeof(*error));
  if (!layout(d, program, error)) {
    error->where = d->location;
    return 0;
  }
  for (size_t i = 0; i < d->insn_count; i++) {
    if (!analyze(d, program, &d->insns[i], error)) {
      return 0;
    }
  }
  for (size_t k = 0; k < sizeof(minimum) / sizeof(minimum[0]); k++) {
    if (!any_insn(d, minimum[k].want)) {
      snprintf(error->message, sizeof(error->message),
               "no instruction of '%s' %s, and a compiler needs one that does",
               d->name, minimum[k].what);
      error->where = d->location;
      snprintf(error->code, sizeof(error->code), "N0113");
      return 0;
    }
  }
  return 1;
}

static void list_registers(FILE *out, const IsaDesc *d, size_t cls,
                           uint64_t mask, int *first) {
  char buffer[32];
  for (int e = 0; e < d->classes[cls].count; e++) {
    if ((mask >> e) & 1) {
      fprintf(out, "%s%s", *first ? "" : ", ",
              isa_reg_name(d, (int)cls, e, buffer, sizeof(buffer)));
      *first = 0;
    }
  }
}

static void list_effect(FILE *out, const IsaDesc *d, const IsaInsn *insn,
                        int defs) {
  const IsaEffects *fx = &insn->effects;
  unsigned operands = defs ? fx->operand_defs : fx->operand_uses;
  uint32_t fields = defs ? fx->field_defs : fx->field_uses;
  int first = 1;
  for (size_t o = 0; o < insn->operand_count; o++) {
    if ((operands >> o) & 1) {
      fprintf(out, "%s%s", first ? "" : ", ", insn->operands[o].name);
      first = 0;
    }
  }
  for (size_t c = 0; c < d->class_count; c++) {
    list_registers(out, d, c, defs ? fx->implicit_defs[c] : fx->implicit_uses[c],
                   &first);
  }
  for (size_t f = 0; f < d->field_count; f++) {
    if ((int)f == d->pc_index && defs) {
      continue;
    }
    if ((fields >> f) & 1) {
      fprintf(out, "%s%s", first ? "" : ", ", d->fields[f]);
      first = 0;
    }
  }
  if (first) {
    fprintf(out, "nothing");
  }
}

void isa_effects_print(FILE *out, const IsaDesc *d) {
  size_t width = 0;
  for (size_t i = 0; i < d->insn_count; i++) {
    size_t n = strlen(d->insns[i].name);
    width = n > width ? n : width;
  }
  for (size_t i = 0; i < d->insn_count; i++) {
    const IsaInsn *insn = &d->insns[i];
    const IsaEffects *fx = &insn->effects;
    fprintf(out, "  %-*s reads ", (int)width, insn->name);
    list_effect(out, d, insn, 0);
    fprintf(out, "; writes ");
    list_effect(out, d, insn, 1);
    if (fx->branches) {
      fprintf(out, "; %s", fx->conditional ? "branches on a condition"
                                           : "always branches");
    }
    if (fx->loads) {
      fprintf(out, "; loads");
    }
    if (fx->stores) {
      fprintf(out, "; stores");
    }
    if (fx->halts) {
      fprintf(out, "; can halt");
    }
    if (fx->traps) {
      fprintf(out, "; can trap");
    }
    if (fx->undecided) {
      fprintf(out, "; %d question%s undecided, so counted as possible",
              fx->undecided, fx->undecided == 1 ? "" : "s");
    }
    fprintf(out, "\n");
  }
}
