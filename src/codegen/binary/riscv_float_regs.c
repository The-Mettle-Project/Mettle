#include "../../common.h"
#include "codegen/binary/riscv_ir_internal.h"

#include <stdlib.h>
#include <string.h>

#define RF_ARGS 64
#define RF_REACH 512
#define RF_TAG 4096
#define RF_CLASSES 256

typedef struct {
  char *name;
  unsigned char arg[RF_ARGS];
  unsigned char result;
  unsigned char addressed;
  unsigned char pinned;
  unsigned char usable;
  unsigned char floats;
  unsigned char want[RF_ARGS];
  unsigned char want_result;
  int score[RF_ARGS];
  int bscore[RF_ARGS];
  int rscore;
  int rbscore;
  int sites;
  int cls;
  const IRFunction *fn;
} RfEntry;

typedef struct {
  unsigned char *kinds;
  unsigned char *want;
  size_t count;
  unsigned char result;
  unsigned char want_result;
  int cls;
} RfCall;

typedef struct {
  char key[RF_ARGS + 4];
  long cycles;
  long bytes;
  int sites;
  unsigned char use;
} RfClass;

static RfEntry *g_rf;
static RfCall *g_rf_calls;
static size_t g_rf_call_count;
static RfClass g_rf_class[RF_CLASSES];
static int g_rf_classes;
static const IRProgram *g_rf_prog;
static uint64_t g_rf_ext;
static int g_rf_indirect;
static int g_rf_xlen;
static size_t g_rf_cap;
static size_t g_rf_used;

static size_t rf_hash(const char *s) {
  size_t h = 2166136261u;
  while (*s) {
    h = (h ^ (unsigned char)*s++) * 16777619u;
  }
  return h;
}

static RfEntry *rf_find(const char *name, int add) {
  size_t i;
  if (!name || !g_rf_cap) {
    return NULL;
  }
  i = rf_hash(name) & (g_rf_cap - 1);
  while (g_rf[i].name) {
    if (strcmp(g_rf[i].name, name) == 0) {
      return &g_rf[i];
    }
    i = (i + 1) & (g_rf_cap - 1);
  }
  if (!add || g_rf_used * 2 >= g_rf_cap) {
    return NULL;
  }
  g_rf[i].name = malloc(strlen(name) + 1);
  if (!g_rf[i].name) {
    return NULL;
  }
  strcpy(g_rf[i].name, name);
  g_rf_used++;
  return &g_rf[i];
}

static void rf_clear(void) {
  size_t i;
  for (i = 0; i < g_rf_cap; i++) {
    free(g_rf[i].name);
  }
  free(g_rf);
  g_rf = NULL;
  for (i = 0; i < g_rf_call_count; i++) {
    free(g_rf_calls[i].kinds);
    free(g_rf_calls[i].want);
  }
  g_rf_classes = 0;
  free(g_rf_calls);
  g_rf_calls = NULL;
  g_rf_call_count = 0;
  g_rf_cap = 0;
  g_rf_used = 0;
}

static int rf_kind(const MtlcType *t, uint64_t extensions);

static int rf_signature_floats(const IRModuleSymbol *s) {
  size_t k;
  int any = s->return_type && rf_kind(s->return_type, g_rf_ext);
  for (k = 0; s->param_types && k < s->param_count; k++) {
    any |= rf_kind(s->param_types[k], g_rf_ext);
  }
  return any;
}

static void rf_take(const char *name) {
  RfEntry *e = rf_find(name, 0);
  const IRModuleSymbol *s;
  if (e) {
    e->addressed = 1;
    return;
  }
  s = name && g_rf_prog ? ir_program_lookup_symbol(g_rf_prog, name) : NULL;
  if (s && s->kind == IR_MODSYM_FUNCTION && rf_signature_floats(s)) {
    g_rf_indirect = 0;
  }
}

static void rf_pin(const char *name) {
  RfEntry *e = rf_find(name, 0);
  if (e) {
    e->pinned = 1;
  }
}

static void rf_take_aliases(const char *name) {
  const char *found[4];
  size_t n = riscv_ir_call_aliases(name, found, 2);
  size_t k;
  n += riscv_ir_call_only_aliases(name, found + n, 1);
  for (k = 0; k < n; k++) {
    rf_pin(found[k]);
  }
  if (n > 0) {
    rf_pin(name);
  }
}

static void rf_take_operand(const IROperand *op) {
  if (op->kind == IR_OPERAND_SYMBOL && op->name) {
    rf_take(op->name);
  }
}

static void rf_take_asm(const char *text) {
  size_t i;
  for (i = 0; text && i < g_rf_cap; i++) {
    if (g_rf[i].name && strstr(text, g_rf[i].name)) {
      g_rf[i].pinned = 1;
    }
  }
}

static void rf_scan_function(const IRFunction *fn) {
  size_t i;
  size_t k;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_INLINE_ASM) {
      rf_take_asm(in->text);
    } else if (in->op == IR_OP_CALL) {
      rf_take_aliases(in->text);
    } else if (in->text) {
      rf_take(in->text);
    }
    rf_take_operand(&in->dest);
    rf_take_operand(&in->lhs);
    rf_take_operand(&in->rhs);
    for (k = 0; k < in->argument_count; k++) {
      rf_take_operand(&in->arguments[k]);
    }
  }
  if (fn->alternative_of) {
    rf_pin(fn->alternative_of);
  }
}

static void rf_scan_symbols(const IRProgram *prog) {
  size_t i;
  size_t k;
  for (i = 0; i < prog->module_symbol_count; i++) {
    const IRModuleSymbol *s = &prog->module_symbols[i];
    if (s->kind == IR_MODSYM_FUNCTION &&
        (s->is_exported || s->is_extern || s->link_name ||
         s->is_c_variadic)) {
      rf_pin(s->name);
    }
    if (s->link_name) {
      rf_pin(s->link_name);
    }
    rf_take(s->init_symbol_ref);
    for (k = 0; k < s->init_reloc_count; k++) {
      rf_take(s->init_relocs[k].symbol);
    }
  }
  for (i = 0; i < prog->alias_global_count; i++) {
    rf_pin(prog->alias_globals[i]);
  }
}

static int rf_mentions(const MtlcType *t, int depth) {
  size_t k;
  int any = 0;
  if (!t) {
    return 0;
  }
  if (depth > 6) {
    return 1;
  }
  if (t->kind == MTLC_TYPE_FUNCTION_POINTER) {
    any = rf_kind(t->fn_return_type, g_rf_ext) ||
          rf_mentions(t->fn_return_type, depth + 1);
    for (k = 0; t->fn_param_types && k < t->fn_param_count; k++) {
      any |= rf_kind(t->fn_param_types[k], g_rf_ext) ||
             rf_mentions(t->fn_param_types[k], depth + 1);
    }
    return any;
  }
  for (k = 0; t->field_types && k < t->field_count; k++) {
    any |= rf_mentions(t->field_types[k], depth + 1);
  }
  for (k = 0; t->tagged_variant_payloads && k < t->tagged_variant_count;
       k++) {
    any |= rf_mentions(t->tagged_variant_payloads[k], depth + 1);
  }
  return any || rf_mentions(t->base_type, depth + 1);
}

static int rf_boundary(const IRModuleSymbol *s) {
  size_t k;
  int any = rf_mentions(s->type, 0) || rf_mentions(s->return_type, 0);
  for (k = 0; s->param_types && k < s->param_count; k++) {
    any |= rf_mentions(s->param_types[k], 0);
  }
  return any;
}

static void rf_scan_casts(const IRFunction *fn) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_CAST && rf_mentions(in->value_type, 0) &&
        !(in->lhs.kind == IR_OPERAND_SYMBOL && rf_find(in->lhs.name, 0))) {
      g_rf_indirect = 0;
    }
  }
}

static void rf_scan_boundary(const IRProgram *prog) {
  size_t i;
  for (i = 0; i < prog->module_symbol_count; i++) {
    const IRModuleSymbol *s = &prog->module_symbols[i];
    if ((s->is_exported || s->is_extern || s->link_name) && rf_boundary(s)) {
      g_rf_indirect = 0;
    }
  }
  for (i = 0; i < prog->function_count; i++) {
    const IRFunction *fn = prog->functions[i];
    const IRModuleSymbol *s = ir_program_lookup_symbol(prog, fn->name);
    if (fn->is_exported && (!s || rf_boundary(s))) {
      g_rf_indirect = 0;
    }
    rf_scan_casts(fn);
  }
}

static int rf_kind(const MtlcType *t, uint64_t extensions) {
  if (!t) {
    return 0;
  }
  if (t->kind == MTLC_TYPE_FLOAT32 && (extensions & RISCV_EXT_F)) {
    return 32;
  }
  if (t->kind == MTLC_TYPE_FLOAT64 && (extensions & RISCV_EXT_D)) {
    return 64;
  }
  return 0;
}

static const MtlcType *rf_param(const IRProgram *prog,
                                const IRModuleSymbol *self,
                                const IRFunction *fn, size_t k) {
  if (self && k < self->param_count && self->param_types &&
      self->param_types[k]) {
    return self->param_types[k];
  }
  return fn->parameter_types && fn->parameter_types[k]
             ? ir_program_lookup_type(prog, fn->parameter_types[k])
             : NULL;
}

static int rf_candidate(const IRFunction *fn) {
  const char *name = fn->name;
  return name && fn->instruction_count > 0 && !fn->is_exported &&
         !fn->is_naked && !fn->is_interrupt && !fn->is_kernel &&
         !fn->is_swappable && !fn->alternative_of &&
         fn->parameter_count <= RF_ARGS && strcmp(name, "main") != 0 &&
         strcmp(name, "_start") != 0 &&
         (strncmp(name, "__", 2) != 0 || strncmp(name, "__lam_", 6) == 0) &&
         strncmp(name, "mettle_", 7) != 0;
}

static int rf_describe(const IRProgram *prog, const IRFunction *fn,
                       uint64_t extensions) {
  const IRModuleSymbol *self = ir_program_lookup_symbol(prog, fn->name);
  RfEntry *e;
  size_t k;
  int any = 0;
  if (!fn->name) {
    return 1;
  }
  e = rf_find(fn->name, 1);
  if (!e) {
    return 0;
  }
  e->fn = fn;
  e->cls = -1;
  e->usable = (unsigned char)rf_candidate(fn);
  for (k = 0; k < fn->parameter_count && k < RF_ARGS; k++) {
    e->arg[k] = (unsigned char)rf_kind(rf_param(prog, self, fn, k),
                                       extensions);
    any |= e->arg[k];
  }
  e->result = (unsigned char)rf_kind(
      self && self->return_type
          ? self->return_type
          : fn->return_type_name
                ? ir_program_lookup_type(prog, fn->return_type_name)
                : NULL,
      extensions);
  e->floats = (unsigned char)(any || e->result);
  memcpy(e->want, e->arg, sizeof(e->want));
  e->want_result = e->result;
  return 1;
}


static int rf_named(const IROperand *op, const char *name) {
  return (op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL) &&
         op->name && strcmp(op->name, name) == 0;
}

static const RfEntry *rf_entry(const char *name);

static int rf_decided(const RfEntry *e) {
  return e->usable && !e->pinned && !e->addressed && e->floats;
}

static const RfEntry *rf_live(const char *name) {
  return rf_entry(name);
}

static int g_rf_body;

static RfCall *rf_call_of(const IRInstruction *in) {
  size_t at = (size_t)(in->float_bits - RF_TAG);
  return in->op == IR_OP_CALL_INDIRECT && in->float_bits >= RF_TAG &&
                 at < g_rf_call_count
             ? &g_rf_calls[at]
             : NULL;
}

static int rf_indirect_arg(const IRInstruction *in, const char *name) {
  const RfCall *c = rf_call_of(in);
  size_t k;
  int sum = 0;
  for (k = 0; k < in->argument_count; k++) {
    if (rf_named(&in->arguments[k], name)) {
      sum += c && k < c->count && c->kinds[k] ? 1 + g_rf_body : -1;
    }
  }
  return sum;
}

static int rf_class(const unsigned char *kinds, size_t count,
                    unsigned char result) {
  char key[RF_ARGS + 4];
  size_t n = 0;
  size_t k;
  int i;
  for (k = 0; k < count; k++) {
    if (kinds[k] && n < RF_ARGS) {
      key[n++] = kinds[k] == 32 ? 's' : 'd';
    }
  }
  if (n == 0 && !result) {
    return -1;
  }
  key[n++] = '>';
  key[n++] = result == 32 ? 's' : result == 64 ? 'd' : '-';
  key[n] = 0;
  for (i = 0; i < g_rf_classes; i++) {
    if (strcmp(g_rf_class[i].key, key) == 0) {
      return i;
    }
  }
  if (g_rf_classes == RF_CLASSES) {
    g_rf_indirect = 0;
    return -1;
  }
  strcpy(g_rf_class[g_rf_classes].key, key);
  g_rf_class[g_rf_classes].use = 1;
  return g_rf_classes++;
}

static int rf_callee(const char *callee, size_t k) {
  const RfEntry *e = rf_find(callee, 0);
  if (!e) {
    return 0;
  }
  return rf_live(callee) && k < RF_ARGS && e->arg[k] ? 1 + g_rf_body : -1;
}

static int rf_uses(const IRFunction *fn, size_t from, const char *name,
                   int depth);

static int rf_use(const IRFunction *fn, size_t at, const char *name,
                  int depth) {
  const IRInstruction *in = &fn->instructions[at];
  size_t k;
  int sum = 0;
  switch (in->op) {
  case IR_OP_UNARY:
    return in->is_float && !(in->text && strstr(in->text, "bits")) ? 1 : -1;
  case IR_OP_ASSIGN:
    return depth > 0 && in->dest.name
               ? rf_uses(fn, at + 1, in->dest.name, depth - 1)
               : 0;
  case IR_OP_CALL:
    for (k = 0; k < in->argument_count; k++) {
      if (rf_named(&in->arguments[k], name)) {
        sum += rf_callee(in->text, k);
      }
    }
    return sum;
  case IR_OP_CALL_INDIRECT:
    return rf_indirect_arg(in, name);
  case IR_OP_BRANCH_ZERO:
  case IR_OP_BRANCH_EQ:
    return -1;
  case IR_OP_BINARY:
  case IR_OP_CAST:
  case IR_OP_SELECT:
    return in->is_float ? 1 : -1;
  default:
    return 0;
  }
}

static int rf_constant(const IROperand *op) {
  return op->kind == IR_OPERAND_INT || op->kind == IR_OPERAND_FLOAT;
}

static int rf_uses(const IRFunction *fn, size_t from, const char *name,
                   int depth) {
  size_t end = fn->instruction_count;
  size_t i;
  size_t k;
  int sum = 0;
  if (from > 0 && end - from > RF_REACH) {
    end = from + RF_REACH;
  }
  for (i = from; i < end; i++) {
    const IRInstruction *in = &fn->instructions[i];
    int used = rf_named(&in->lhs, name) || rf_named(&in->rhs, name);
    for (k = 0; !used && k < in->argument_count; k++) {
      used = rf_named(&in->arguments[k], name);
    }
    if (used) {
      sum += rf_use(fn, i, name, depth);
    }
  }
  return sum;
}

static int rf_source(const IRFunction *fn, size_t at, const IROperand *op,
                     int depth) {
  size_t i = at;
  if (rf_constant(op)) {
    return -1;
  }
  if (op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) {
    return 0;
  }
  while (i-- > 0 && at - i <= RF_REACH) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_STORE || !rf_named(&in->dest, op->name)) {
      continue;
    }
    switch (in->op) {
    case IR_OP_UNARY:
      return in->text && strstr(in->text, "bits") ? -1 : in->is_float ? 1 : -1;
    case IR_OP_ASSIGN:
      return depth > 0 ? rf_source(fn, i, &in->lhs, depth - 1) : 0;
    case IR_OP_CALL:
      return rf_live(in->text) && rf_find(in->text, 0)->result ? 1 + g_rf_body
             : rf_find(in->text, 0)                                 ? -1
                                                                    : 0;
    case IR_OP_CALL_INDIRECT:
      return rf_call_of(in) && rf_call_of(in)->result ? 1 + g_rf_body : -1;
    case IR_OP_CAST:
      return rf_constant(&in->lhs) ? -1 : in->is_float ? 1 : -1;
    case IR_OP_BINARY:
    case IR_OP_SELECT:
      return in->is_float ? 1 : -1;
    default:
      return 0;
    }
  }
  return 0;
}

static void rf_score_direct(const IRFunction *fn, size_t i, RfEntry *e) {
  const IRInstruction *in = &fn->instructions[i];
  RfClass *c = e->cls >= 0 ? &g_rf_class[e->cls] : NULL;
  size_t k;
  int v;
  e->sites++;
  for (k = 0; k < in->argument_count && k < RF_ARGS; k++) {
    if (e->want[k]) {
      v = rf_source(fn, i, &in->arguments[k], 2);
      e->score[k] += v;
      e->bscore[k] += v;
      if (c) {
        c->cycles += v;
        c->bytes += v;
      }
    }
  }
  if (e->want_result && in->dest.name) {
    v = rf_uses(fn, i + 1, in->dest.name, 2);
    e->rscore += v;
    e->rbscore += v;
    if (c) {
      c->cycles += v;
      c->bytes += v;
    }
  }
}

static void rf_score_indirect(const IRFunction *fn, size_t i, RfCall *call) {
  const IRInstruction *in = &fn->instructions[i];
  RfClass *c = &g_rf_class[call->cls];
  size_t k;
  int v;
  c->sites++;
  for (k = 0; k < in->argument_count && k < call->count; k++) {
    if (call->want[k]) {
      v = rf_source(fn, i, &in->arguments[k], 2);
      c->cycles += v;
      c->bytes += v;
    }
  }
  if (call->want_result && in->dest.name) {
    v = rf_uses(fn, i + 1, in->dest.name, 2);
    c->cycles += v;
    c->bytes += v;
  }
}

static void rf_score_calls(const IRFunction *fn) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    RfCall *call = rf_call_of(in);
    RfEntry *e;
    if (call && call->cls >= 0) {
      rf_score_indirect(fn, i, call);
      continue;
    }
    if (in->op != IR_OP_CALL || !rf_live(in->text)) {
      continue;
    }
    e = rf_find(in->text, 0);
    if (rf_decided(e) || e->cls >= 0) {
      rf_score_direct(fn, i, e);
    }
  }
}

static int rf_sign(int v) { return (v > 0) - (v < 0); }

static int rf_param_score(const RfEntry *e, size_t k) {
  const char *name = e->fn->parameter_names[k];
  int plain;
  int passed;
  g_rf_body = 0;
  plain = rf_uses(e->fn, 0, name, 2);
  g_rf_body = 1;
  passed = rf_uses(e->fn, 0, name, 2) > plain;
  g_rf_body = 0;
  if (e->want[k] == 32 && g_rf_xlen == 64) {
    return plain + passed;
  }
  return rf_sign(plain) + passed;
}

static int rf_result_score(const RfEntry *e) {
  const IRFunction *fn = e->fn;
  size_t i;
  int plain = 0;
  int passed = 0;
  for (i = 0; i < fn->instruction_count; i++) {
    if (fn->instructions[i].op == IR_OP_RETURN) {
      g_rf_body = 0;
      plain += rf_source(fn, i, &fn->instructions[i].lhs, 2);
      g_rf_body = 1;
      passed += rf_source(fn, i, &fn->instructions[i].lhs, 2);
    }
  }
  g_rf_body = 0;
  return rf_sign(plain) + (passed > plain);
}

static void rf_score_body(RfEntry *e) {
  const IRFunction *fn = e->fn;
  RfClass *c = e->cls >= 0 ? &g_rf_class[e->cls] : NULL;
  int runs = e->sites + (c ? c->sites : 0);
  size_t k;
  int v;
  for (k = 0; k < fn->parameter_count && k < RF_ARGS; k++) {
    if (e->want[k] && fn->parameter_names && fn->parameter_names[k]) {
      v = rf_param_score(e, k);
      e->score[k] += e->sites * v;
      e->bscore[k] += v;
      if (c) {
        c->cycles += (long)runs * v;
        c->bytes += v;
      }
    }
  }
  if (e->want_result) {
    v = rf_result_score(e);
    e->rscore += e->sites * v;
    e->rbscore += v;
    if (c) {
      c->cycles += (long)runs * v;
      c->bytes += v;
    }
  }
}

static int rf_set(unsigned char *at, unsigned char value) {
  int changed = *at != value;
  *at = value;
  return changed;
}

static int rf_apply_classes(void) {
  size_t i;
  size_t k;
  int changed = 0;
  for (i = 0; i < (size_t)g_rf_classes; i++) {
    RfClass *c = &g_rf_class[i];
    changed |= rf_set(&c->use, (unsigned char)(c->cycles > 0 &&
                                               c->bytes > 0));
  }
  for (i = 0; i < g_rf_call_count; i++) {
    RfCall *call = &g_rf_calls[i];
    int use = call->cls >= 0 && g_rf_class[call->cls].use;
    for (k = 0; k < call->count; k++) {
      call->kinds[k] = use ? call->want[k] : 0;
    }
    call->result = use ? call->want_result : 0;
  }
  for (i = 0; i < g_rf_cap; i++) {
    RfEntry *e = &g_rf[i];
    int use;
    if (!e->name || e->cls < 0) {
      continue;
    }
    use = g_rf_class[e->cls].use;
    for (k = 0; k < RF_ARGS; k++) {
      e->arg[k] = use ? e->want[k] : 0;
    }
    e->result = use ? e->want_result : 0;
  }
  return changed;
}

static int rf_round(const IRProgram *prog) {
  size_t i;
  size_t k;
  int changed = 0;
  for (i = 0; i < g_rf_cap; i++) {
    memset(g_rf[i].score, 0, sizeof(g_rf[i].score));
    memset(g_rf[i].bscore, 0, sizeof(g_rf[i].bscore));
    g_rf[i].rscore = 0;
    g_rf[i].rbscore = 0;
    g_rf[i].sites = 0;
  }
  for (i = 0; i < (size_t)g_rf_classes; i++) {
    g_rf_class[i].cycles = 0;
    g_rf_class[i].bytes = 0;
    g_rf_class[i].sites = 0;
  }
  for (i = 0; i < prog->function_count; i++) {
    rf_score_calls(prog->functions[i]);
  }
  for (i = 0; i < g_rf_cap; i++) {
    if (g_rf[i].name && (rf_decided(&g_rf[i]) || g_rf[i].cls >= 0)) {
      rf_score_body(&g_rf[i]);
    }
  }
  for (i = 0; i < g_rf_cap; i++) {
    RfEntry *e = &g_rf[i];
    if (!e->name || !rf_decided(e)) {
      continue;
    }
    for (k = 0; k < RF_ARGS; k++) {
      changed |= rf_set(&e->arg[k], e->score[k] > 0 && e->bscore[k] > 0
                                        ? e->want[k]
                                        : 0);
    }
    changed |= rf_set(&e->result, e->rscore > 0 && e->rbscore > 0
                                      ? e->want_result
                                      : 0);
  }
  return rf_apply_classes() | changed;
}

static void rf_decide(const IRProgram *prog) {
  size_t i;
  size_t k;
  int round;
  for (round = 0; round < 4 && rf_round(prog); round++) {
  }
  for (i = 0; i < g_rf_cap; i++) {
    RfEntry *e = &g_rf[i];
    int any = 0;
    for (k = 0; k < RF_ARGS; k++) {
      any |= e->arg[k];
    }
    e->floats = (unsigned char)(any || e->result);
  }
}

static const MtlcType *rf_local_type(const IRProgram *prog,
                                     const IRFunction *fn,
                                     const IROperand *op) {
  size_t i;
  for (i = 0; i < fn->parameter_count; i++) {
    if (fn->parameter_names && fn->parameter_names[i] &&
        strcmp(fn->parameter_names[i], op->name) == 0) {
      return rf_param(prog, ir_program_lookup_symbol(prog, fn->name), fn,
                      i);
    }
  }
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL && rf_named(&in->dest, op->name) &&
        in->text) {
      return ir_program_lookup_type(prog, in->text);
    }
  }
  return NULL;
}

static int rf_arg_kind(const IRProgram *prog, const IRFunction *fn,
                       const IRInstruction *in, size_t k) {
  const IROperand *op = &in->arguments[k];
  const MtlcType *t = in->argument_types ? in->argument_types[k] : NULL;
  if (t) {
    return rf_kind(t, g_rf_ext);
  }
  if (op->float_bits) {
    return op->float_bits == 32 || op->float_bits == 64
               ? rf_kind(mtlc_type_scalar(op->float_bits == 32
                                              ? MTLC_TYPE_FLOAT32
                                              : MTLC_TYPE_FLOAT64),
                         g_rf_ext)
               : -1;
  }
  if (op->kind == IR_OPERAND_INT || op->kind == IR_OPERAND_STRING) {
    return 0;
  }
  if (op->kind == IR_OPERAND_SYMBOL && op->name) {
    t = rf_local_type(prog, fn, op);
    return t ? rf_kind(t, g_rf_ext) : -1;
  }
  return -1;
}

static int rf_call_kinds(const IRProgram *prog, const IRFunction *fn,
                         const IRInstruction *in, RfCall *out) {
  size_t k;
  out->count = in->argument_count;
  out->kinds = calloc(in->argument_count + 1, 1);
  if (!out->kinds) {
    return 0;
  }
  if ((in->dest.kind != IR_OPERAND_NONE && !in->value_type) ||
      in->c_variadic_fixed > 0) {
    g_rf_indirect = 0;
  }
  out->result = (unsigned char)rf_kind(in->value_type, g_rf_ext);
  for (k = 0; k < in->argument_count; k++) {
    int kind = rf_arg_kind(prog, fn, in, k);
    if (kind < 0) {
      g_rf_indirect = 0;
      kind = 0;
    }
    out->kinds[k] = (unsigned char)kind;
  }
  out->want = malloc(in->argument_count + 1);
  if (!out->want) {
    free(out->kinds);
    return 0;
  }
  memcpy(out->want, out->kinds, in->argument_count + 1);
  out->want_result = out->result;
  out->cls = rf_class(out->kinds, out->count, out->result);
  return 1;
}

static int rf_tag_calls(IRProgram *prog, int tag) {
  size_t i;
  size_t j;
  for (i = 0; i < prog->function_count; i++) {
    IRFunction *fn = prog->functions[i];
    for (j = 0; j < fn->instruction_count; j++) {
      IRInstruction *in = &fn->instructions[j];
      RfCall call;
      RfCall *grown;
      if (in->op != IR_OP_CALL_INDIRECT) {
        continue;
      }
      if (tag < 0) {
        in->float_bits = 0;
        continue;
      }
      if (!tag) {
        if (!rf_call_kinds(prog, fn, in, &call)) {
          return 0;
        }
        free(call.kinds);
        free(call.want);
        continue;
      }
      grown = realloc(g_rf_calls, (g_rf_call_count + 1) * sizeof(*grown));
      if (!grown) {
        return 0;
      }
      g_rf_calls = grown;
      if (!rf_call_kinds(prog, fn, in, &g_rf_calls[g_rf_call_count])) {
        return 0;
      }
      in->float_bits = RF_TAG + (int)g_rf_call_count++;
    }
  }
  return 1;
}

int riscv_float_regs_note(const IRProgram *prog, int xlen,
                          uint64_t extensions) {
  size_t i;
  rf_clear();
  g_rf_xlen = xlen;
  g_rf_prog = prog;
  g_rf_ext = extensions;
  g_rf_indirect = 1;
  if (!(extensions & RISCV_EXT_F) ||
      (extensions & RISCV_EXT_ZFINX) || mettle_env_flag("METTLE_RISCV_INT_FLOAT_ARGS")) {
    return rf_tag_calls((IRProgram *)prog, -1);
  }
  g_rf_cap = 64;
  while (g_rf_cap < prog->function_count * 4) {
    g_rf_cap *= 2;
  }
  g_rf = calloc(g_rf_cap, sizeof(*g_rf));
  if (!g_rf) {
    g_rf_cap = 0;
    return 0;
  }
  for (i = 0; i < prog->function_count; i++) {
    if (!rf_describe(prog, prog->functions[i], extensions)) {
      rf_clear();
      return 0;
    }
  }
  for (i = 0; i < prog->function_count; i++) {
    rf_scan_function(prog->functions[i]);
  }
  rf_scan_symbols(prog);
  rf_scan_boundary(prog);
  for (i = 0; i < g_rf_cap; i++) {
    const RfEntry *e = &g_rf[i];
    if (e->name && e->addressed && e->floats && (!e->usable || e->pinned)) {
      g_rf_indirect = 0;
    }
  }
  if (!rf_tag_calls((IRProgram *)prog, 0) ||
      !rf_tag_calls((IRProgram *)prog, g_rf_indirect ? 1 : -1)) {
    rf_clear();
    return 0;
  }
  for (i = 0; g_rf_indirect && i < g_rf_cap; i++) {
    RfEntry *e = &g_rf[i];
    if (e->name && e->addressed && e->usable && !e->pinned && e->floats) {
      e->cls = rf_class(e->want, e->fn->parameter_count, e->want_result);
    }
  }
  rf_decide(prog);
  g_rf_prog = NULL;
  return 1;
}

static const RfEntry *rf_entry(const char *name) {
  const RfEntry *e = rf_find(name, 0);
  return e && e->usable && !e->pinned && e->floats &&
                 (!e->addressed || g_rf_indirect)
             ? e
             : NULL;
}

int riscv_float_regs_arg(const char *fn, size_t k) {
  const RfEntry *e = rf_entry(fn);
  return e && k < RF_ARGS ? e->arg[k] : 0;
}

int riscv_float_regs_result(const char *fn) {
  const RfEntry *e = rf_entry(fn);
  return e ? e->result : 0;
}

int riscv_float_regs_used(const char *fn) { return rf_entry(fn) != NULL; }

int rv_freg_indirect(const RvProgram *p) {
  return !p->object && g_rf && g_rf_indirect;
}

const unsigned char *rv_freg_call(const RvProgram *p, const IRInstruction *in,
                                  size_t count, int *result) {
  size_t at = (size_t)(in->float_bits - RF_TAG);
  if (!rv_freg_indirect(p) || in->float_bits < RF_TAG ||
      at >= g_rf_call_count || g_rf_calls[at].count != count) {
    return NULL;
  }
  *result = g_rf_calls[at].result;
  return g_rf_calls[at].kinds;
}

int rv_layout_kinds(const RvProgram *p, RiscvArgSpec *specs,
                    const unsigned char *kinds, int count,
                    RiscvArgLocation *locs, int *stack) {
  int k;
  for (k = 0; k < count; k++) {
    if (kinds[k]) {
      return riscv_compute_float_layout(p->abi, specs, kinds, count, locs,
                                        stack);
    }
  }
  return riscv_compute_arg_layout(p->abi, specs, count, locs, stack);
}

int rv_freg_result(const RvProgram *p, const char *fn) {
  return p->object ? 0 : riscv_float_regs_result(fn);
}

int rv_freg_used(const RvProgram *p, const char *fn) {
  return !p->object && riscv_float_regs_used(fn);
}

int rv_layout_args(const RvProgram *p, const char *fn, RiscvArgSpec *specs,
                   int base, int count, RiscvArgLocation *locs, int *stack) {
  unsigned char *floats;
  int k;
  int ok;
  if (!rv_freg_used(p, fn)) {
    return riscv_compute_arg_layout(p->abi, specs, count + base, locs, stack);
  }
  floats = calloc((size_t)count + (size_t)base + 1, 1);
  if (!floats) {
    return 0;
  }
  for (k = 0; k < count; k++) {
    floats[base + k] = (unsigned char)riscv_float_regs_arg(fn, (size_t)k);
  }
  ok = riscv_compute_float_layout(p->abi, specs, floats, count + base, locs,
                                  stack);
  free(floats);
  return ok;
}

static int rf_wide_entry(const RvProgram *p, const char *fn) {
  const RfEntry *e = p->object ? NULL : rf_entry(fn);
  size_t k;
  int wide = e && e->result == 64;
  for (k = 0; e && k < RF_ARGS; k++) {
    wide |= e->arg[k] == 64;
  }
  return wide;
}

int rv_freg_wide(const RvProgram *p, const char *fn, const IRInstruction *in) {
  const unsigned char *kinds;
  size_t k;
  int result = 0;
  int wide;
  if (p->xlen != 32) {
    return 0;
  }
  if (!in) {
    return rf_wide_entry(p, fn);
  }
  if (in->op == IR_OP_CALL) {
    return rf_wide_entry(p, in->text);
  }
  if (in->op != IR_OP_CALL_INDIRECT) {
    return 0;
  }
  kinds = rv_freg_call(p, in, in->argument_count, &result);
  wide = kinds && result == 64;
  for (k = 0; kinds && k < in->argument_count; k++) {
    wide |= kinds[k] == 64;
  }
  return wide;
}
