#include "codegen/binary/riscv_ir_internal.h"
#include "common.h"
#include "codegen/target.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int rv_is_named(const IRInstruction *in, const char *name) {
  return in->op == IR_OP_CALL && in->text && strcmp(in->text, name) == 0;
}

int rv_is_check_routine(const char *name) {
  return name && (strcmp(name, RV_CHECK_NULL) == 0 ||
                  strcmp(name, RV_CHECK_BOUNDS) == 0 ||
                  strcmp(name, RV_CHECK_DIVIDE) == 0);
}

static int rv_is_trap(const IRInstruction *in) {
  return rv_is_named(in, "mettle_crash_trap") ||
         rv_is_named(in, "mettle_crash_trap_ex") ||
         (in->op == IR_OP_CALL && rv_is_check_routine(in->text));
}

static int rv_defined(const RvProgram *p, const char *name) {
  RvFnInfo *info = rv_find_fn(p, name);
  return info && info->label >= 0;
}

static int rv_is_memory_builtin(const RvProgram *p, const IRInstruction *in) {
  if (!rv_is_named(in, "memset") && !rv_is_named(in, "memcpy") &&
      !rv_is_named(in, "memmove")) {
    return 0;
  }
  return !rv_defined(p, in->text) && in->argument_count == 3;
}

int rv_is_builtin_call(const RvProgram *p, const IRInstruction *in) {
  return (rv_is_trap(in) &&
          (rv_is_check_routine(in->text) || !rv_defined(p, in->text))) ||
         rv_hard_float(in) != NULL ||
         rv_is_memory_builtin(p, in) ||
         rv_is_named(in, IR_SYSCALL_CALL_NAME);
}

typedef struct {
  const MtlcType *env;
  MtlcType *const *params;
  size_t count;
  const MtlcType *ret;
  int known;
} RvIndirectSig;

static const IRInstruction *rv_temp_def(RvFunc *f, const char *name) {
  size_t i;
  for (i = 0; i < f->fn->instruction_count; i++) {
    const IRInstruction *def = &f->fn->instructions[i];
    if (def->dest.kind == IR_OPERAND_TEMP && def->dest.name &&
        strcmp(def->dest.name, name) == 0) {
      return def;
    }
  }
  return NULL;
}

static const MtlcType *rv_fn_pointer_or_null(const MtlcType *t) {
  return t && t->kind == MTLC_TYPE_FUNCTION_POINTER ? t : NULL;
}

static int rv_is_binary(const IRInstruction *def, const char *op) {
  return def && def->op == IR_OP_BINARY && !def->is_float && def->text &&
         strcmp(def->text, op) == 0;
}

static int rv_scaled_by(RvFunc *f, const IROperand *op, long long size) {
  const IRInstruction *def;
  const IROperand *k;
  if (op->kind != IR_OPERAND_TEMP || !op->name || size <= 0) {
    return 0;
  }
  def = rv_temp_def(f, op->name);
  if (rv_is_binary(def, "*")) {
    k = def->rhs.kind == IR_OPERAND_INT ? &def->rhs : &def->lhs;
    return k->kind == IR_OPERAND_INT && k->int_value % size == 0;
  }
  if (rv_is_binary(def, "<<") && def->rhs.kind == IR_OPERAND_INT &&
      def->rhs.int_value >= 0 && def->rhs.int_value < 31) {
    return (1LL << def->rhs.int_value) % size == 0;
  }
  return 0;
}

static const MtlcType *rv_fn_field_at(const MtlcType *t, long long offset,
                                      int any_element, int depth) {
  size_t k;
  if (!t || depth > 8 || offset < 0) {
    return NULL;
  }
  if (t->kind == MTLC_TYPE_FUNCTION_POINTER) {
    return offset == 0 ? t : NULL;
  }
  if (t->kind == MTLC_TYPE_ARRAY && t->base_type && t->base_type->size > 0) {
    if (any_element && t->base_type->kind != MTLC_TYPE_FUNCTION_POINTER) {
      return NULL;
    }
    return rv_fn_field_at(t->base_type,
                          offset % (long long)t->base_type->size, 0,
                          depth + 1);
  }
  if (any_element || t->kind != MTLC_TYPE_STRUCT || !t->field_types ||
      !t->field_offsets) {
    return NULL;
  }
  for (k = t->field_count; k-- > 0;) {
    long long start = (long long)t->field_offsets[k];
    if (t->field_types[k] && offset >= start &&
        offset - start < (long long)t->field_types[k]->size) {
      return rv_fn_field_at(t->field_types[k], offset - start, 0, depth + 1);
    }
  }
  return NULL;
}

typedef struct {
  long long offset;
  const IROperand *scaled[4];
  int scaled_count;
  int any_element;
} RvPlace;

static int rv_place_strides(RvFunc *f, const RvPlace *place, long long size) {
  int k;
  if (place->any_element || place->scaled_count == 0 || size <= 0) {
    return 0;
  }
  for (k = 0; k < place->scaled_count; k++) {
    if (!rv_scaled_by(f, place->scaled[k], size)) {
      return 0;
    }
  }
  return 1;
}

static const MtlcType *rv_place_resolve(RvFunc *f, const MtlcType *t,
                                        int through_pointer,
                                        const RvPlace *place) {
  long long size;
  long long rest;
  int unknown = place->any_element || place->scaled_count > 0;
  if (!t) {
    return NULL;
  }
  if (through_pointer) {
    size = (long long)t->size;
    if (!unknown) {
      return rv_fn_field_at(t, place->offset, 0, 0);
    }
    if (!rv_place_strides(f, place, size)) {
      return NULL;
    }
    rest = place->offset % size;
    return rv_fn_field_at(t, rest < 0 ? rest + size : rest, 0, 0);
  }
  if (unknown && t->kind == MTLC_TYPE_ARRAY && t->base_type &&
      rv_place_strides(f, place, (long long)t->base_type->size)) {
    return rv_fn_field_at(t, place->offset, 0, 0);
  }
  return rv_fn_field_at(t, place->offset, unknown, 0);
}

static int rv_place_step(RvFunc *f, const IRInstruction *def,
                         RvPlace *place) {
  if (def->rhs.kind == IR_OPERAND_INT) {
    place->offset += def->rhs.int_value;
    return 1;
  }
  if (!rv_scaled_by(f, &def->rhs, f->p->word)) {
    return 0;
  }
  if (place->scaled_count < 4) {
    place->scaled[place->scaled_count++] = &def->rhs;
  } else {
    place->any_element = 1;
  }
  return 1;
}

static const MtlcType *rv_place_fn_type(RvFunc *f, const IROperand *addr) {
  RvPlace place;
  int steps = 0;
  const IRInstruction *def;
  RvValue *v;
  memset(&place, 0, sizeof(place));
  while (addr->kind == IR_OPERAND_TEMP && addr->name && steps++ < 8) {
    def = rv_temp_def(f, addr->name);
    if (def && def->op == IR_OP_ADDRESS_OF &&
        def->lhs.kind == IR_OPERAND_SYMBOL && def->lhs.name) {
      v = rv_value(f, def->lhs.name);
      return v ? rv_place_resolve(f, v->type, 0, &place) : NULL;
    }
    if (!rv_is_binary(def, "+") || !rv_place_step(f, def, &place)) {
      return NULL;
    }
    addr = &def->lhs;
  }
  if (addr->kind == IR_OPERAND_SYMBOL && addr->name) {
    v = rv_value(f, addr->name);
    if (v && v->kind != RV_VAL_FUNC && v->type &&
        v->type->kind == MTLC_TYPE_POINTER) {
      return rv_place_resolve(f, v->type->base_type, 1, &place);
    }
  }
  return NULL;
}

static const MtlcType *rv_def_fn_type(RvFunc *f, const IRInstruction *def) {
  const IRModuleSymbol *callee;
  if (!def) {
    return NULL;
  }
  if (def->value_type) {
    return rv_fn_pointer_or_null(def->value_type);
  }
  if (def->op == IR_OP_CALL) {
    callee = rv_module_function(f->p, def->text);
    return callee ? rv_fn_pointer_or_null(callee->return_type) : NULL;
  }
  if (def->op == IR_OP_LOAD && def->rhs.kind == IR_OPERAND_INT &&
      def->rhs.int_value == f->p->word) {
    return rv_place_fn_type(f, &def->lhs);
  }
  return NULL;
}

static const MtlcType *rv_operand_fn_type(RvFunc *f, const IROperand *op) {
  RvValue *v;
  if (!op->name) {
    return NULL;
  }
  if (op->kind == IR_OPERAND_TEMP) {
    return rv_def_fn_type(f, rv_temp_def(f, op->name));
  }
  if (op->kind != IR_OPERAND_SYMBOL) {
    return NULL;
  }
  v = rv_value(f, op->name);
  return v ? rv_fn_pointer_or_null(v->type) : NULL;
}

static int rv_same_operand(const IROperand *a, const IROperand *b) {
  return a->kind == b->kind && a->name && b->name &&
         strcmp(a->name, b->name) == 0;
}

static int rv_ir_return_by_pointer(const MtlcType *t);

static const IRInstruction *rv_env_load(RvFunc *f, const IRInstruction *in) {
  const IRInstruction *def;
  const MtlcType *fp;
  size_t env;
  if (in->lhs.kind != IR_OPERAND_TEMP || !in->lhs.name) {
    return NULL;
  }
  def = rv_temp_def(f, in->lhs.name);
  if (!def || def->op != IR_OP_LOAD) {
    return NULL;
  }
  env = rv_ir_return_by_pointer(in->value_type) ? 1 : 0;
  if (in->argument_count <= env) {
    return NULL;
  }
  if (rv_same_operand(&in->arguments[env], &def->lhs)) {
    return def;
  }
  fp = rv_operand_fn_type(f, &def->lhs);
  return fp && fp->closure_env &&
                 in->argument_count == fp->fn_param_count + 1 + env
             ? def
             : NULL;
}

static int rv_cast_keeps_word(RvFunc *f, const IRInstruction *def) {
  const MtlcType *to;
  int is_unsigned = 0;
  if (def->op != IR_OP_CAST || def->is_float) {
    return 0;
  }
  to = rv_lookup_type(f->p, def->text);
  if (!to) {
    to = def->value_type;
  }
  return to && !rv_type_is_float(to) && !rv_type_is_aggregate(to) &&
         rv_scalar_width(to, f->p->word, &is_unsigned) >= f->p->word;
}

static const IRModuleSymbol *rv_callee_function(RvFunc *f,
                                                const IRInstruction *in) {
  const IROperand *named = &in->lhs;
  RvValue *v;
  int steps = 0;
  while (named->kind == IR_OPERAND_TEMP && named->name && steps++ < 4) {
    const IRInstruction *def = rv_temp_def(f, named->name);
    if (!def || (def->op != IR_OP_ADDRESS_OF && !rv_cast_keeps_word(f, def))) {
      return NULL;
    }
    named = &def->lhs;
  }
  if (named->kind != IR_OPERAND_SYMBOL || !named->name) {
    return NULL;
  }
  v = rv_value(f, named->name);
  return v && v->kind == RV_VAL_FUNC ? rv_module_function(f->p, named->name)
                                     : NULL;
}

static const IRModuleSymbol *rv_stored_function(RvFunc *f,
                                                const IRInstruction *def) {
  const IROperand *named = &def->lhs;
  RvValue *v;
  if (def->op == IR_OP_ASSIGN && named->kind == IR_OPERAND_TEMP &&
      named->name) {
    def = rv_temp_def(f, named->name);
    if (!def) {
      return NULL;
    }
    named = &def->lhs;
  }
  if ((def->op != IR_OP_ADDRESS_OF && def->op != IR_OP_ASSIGN) ||
      named->kind != IR_OPERAND_SYMBOL || !named->name) {
    return NULL;
  }
  v = rv_value(f, named->name);
  return v && v->kind == RV_VAL_FUNC ? rv_module_function(f->p, named->name)
                                     : NULL;
}

static int rv_same_signature(const IRModuleSymbol *a,
                             const IRModuleSymbol *b) {
  size_t k;
  if (a->param_count != b->param_count || a->return_type != b->return_type) {
    return 0;
  }
  for (k = 0; k < a->param_count; k++) {
    if (a->param_types[k] != b->param_types[k]) {
      return 0;
    }
  }
  return 1;
}

static const IRModuleSymbol *rv_only_stored_function(RvFunc *f,
                                                     const IROperand *op) {
  const IRModuleSymbol *found = NULL;
  const IRModuleSymbol *one;
  RvValue *v;
  size_t i;
  if (op->kind != IR_OPERAND_SYMBOL || !op->name) {
    return NULL;
  }
  v = rv_value(f, op->name);
  if (!v || (v->kind != RV_VAL_LOCAL && v->kind != RV_VAL_TEMP)) {
    return NULL;
  }
  for (i = 0; i < f->fn->instruction_count; i++) {
    const IRInstruction *in = &f->fn->instructions[i];
    if (in->op == IR_OP_ADDRESS_OF && in->lhs.kind == IR_OPERAND_SYMBOL &&
        in->lhs.name && strcmp(in->lhs.name, op->name) == 0) {
      return NULL;
    }
    if (in->op == IR_OP_DECLARE_LOCAL || in->dest.kind != IR_OPERAND_SYMBOL ||
        !in->dest.name || strcmp(in->dest.name, op->name) != 0) {
      continue;
    }
    one = rv_stored_function(f, in);
    if (!one || !one->param_types ||
        (found && !rv_same_signature(found, one))) {
      return NULL;
    }
    found = one;
  }
  return found;
}

static int rv_plain_field_call(RvFunc *f, const IRInstruction *in,
                               const IRInstruction *load) {
  const MtlcType *held = rv_operand_fn_type(f, &load->lhs);
  const MtlcType *fp = rv_operand_fn_type(f, &in->lhs);
  size_t ret = rv_ir_return_by_pointer(in->value_type) ? 1 : 0;
  return !held && fp && !fp->closure_env &&
         in->argument_count == fp->fn_param_count + ret;
}

static const MtlcType *rv_operand_type(RvFunc *f, const IROperand *op) {
  const IRInstruction *def;
  const IRModuleSymbol *callee;
  RvValue *v;
  if (!op->name) {
    return NULL;
  }
  if (op->kind == IR_OPERAND_TEMP) {
    def = rv_temp_def(f, op->name);
    if (!def) {
      return NULL;
    }
    if (def->value_type) {
      return def->value_type;
    }
    callee = def->op == IR_OP_CALL ? rv_module_function(f->p, def->text) : NULL;
    return callee ? callee->return_type : NULL;
  }
  if (op->kind != IR_OPERAND_SYMBOL) {
    return NULL;
  }
  v = rv_value(f, op->name);
  return v ? v->type : NULL;
}

/* a closure environment's first field is its code pointer, whose type is the call's signature */
static const MtlcType *rv_env_code_type(const MtlcType *env) {
  const MtlcType *s;
  const MtlcType *code;
  if (!env || env->kind != MTLC_TYPE_POINTER || !env->base_type) {
    return NULL;
  }
  s = env->base_type;
  if (s->kind != MTLC_TYPE_STRUCT || s->field_count == 0 || !s->field_types ||
      !s->field_offsets || s->field_offsets[0] != 0) {
    return NULL;
  }
  code = s->field_types[0];
  if (!code || code->kind != MTLC_TYPE_FUNCTION_POINTER || code->closure_env ||
      code->fn_param_count == 0 || !code->fn_param_types) {
    return NULL;
  }
  return code;
}

static int rv_indirect_signature(RvFunc *f, const IRInstruction *in,
                                 RvIndirectSig *sig) {
  static const MtlcType env_pointer = {.kind = MTLC_TYPE_POINTER};
  const IRModuleSymbol *target = rv_callee_function(f, in);
  const IRInstruction *load;
  const MtlcType *fp;
  memset(sig, 0, sizeof(*sig));
  if (!target && !rv_operand_fn_type(f, &in->lhs)) {
    target = rv_only_stored_function(f, &in->lhs);
    if (target && target->param_count != in->argument_count &&
        !(rv_ir_return_by_pointer(target->return_type) &&
          target->param_count + 1 == in->argument_count)) {
      target = NULL;
    }
  }
  if (target && target->param_types) {
    sig->params = target->param_types;
    sig->count = target->param_count;
    sig->ret = target->return_type;
    return sig->known = 1;
  }
  load = rv_env_load(f, in);
  if (load && rv_plain_field_call(f, in, load)) {
    load = NULL;
  }
  if (load) {
    fp = rv_operand_fn_type(f, &load->lhs);
    if (!fp || !fp->closure_env) {
      fp = rv_env_code_type(rv_operand_type(f, &load->lhs));
      if (fp) {
        sig->params = fp->fn_param_types;
        sig->count = fp->fn_param_count;
        sig->ret = fp->fn_return_type;
        return sig->known = 1;
      }
      sig->env = &env_pointer;
      return 0;
    }
    sig->env = fp;
  } else {
    fp = rv_operand_fn_type(f, &in->lhs);
  }
  if (!fp) {
    return 0;
  }
  sig->params = fp->fn_param_types;
  sig->count = fp->fn_param_count + (sig->env ? 1 : 0);
  sig->ret = fp->fn_return_type;
  return sig->known = 1;
}

int rv_indirect_signature_known(RvFunc *f, const IRInstruction *in) {
  RvIndirectSig sig;
  return in->op == IR_OP_CALL_INDIRECT && rv_indirect_signature(f, in, &sig);
}

static const MtlcType *rv_arg_type(RvFunc *f, const IRInstruction *in,
                                   size_t k) {
  const IRModuleSymbol *callee = rv_module_function(f->p, in->text);
  RvValue *v;
  if (callee && k < callee->param_count && callee->param_types &&
      callee->param_types[k]) {
    return callee->param_types[k];
  }
  if (in->argument_types && in->argument_types[k]) {
    return in->argument_types[k];
  }
  if (callee && callee->is_c_variadic && k >= callee->param_count &&
      (in->arguments[k].kind == IR_OPERAND_SYMBOL ||
       in->arguments[k].kind == IR_OPERAND_TEMP)) {
    v = rv_value(f, in->arguments[k].name);
    return v ? v->type : NULL;
  }
  v = in->arguments[k].kind == IR_OPERAND_SYMBOL
          ? rv_value(f, in->arguments[k].name)
          : NULL;
  return v && rv_type_is_aggregate(v->type) ? v->type : NULL;
}

static int rv_scalar_arg_size(RvFunc *f, const MtlcType *type) {
  int is_unsigned = 0;
  int width = rv_scalar_width(type, f->p->word, &is_unsigned);
  return width > f->p->word ? width : f->p->word;
}

static void rv_describe(RvFunc *f, const MtlcType *type, RvArgType *out) {
  out->type = type;
  out->aggregate = rv_type_is_aggregate(type);
  out->size = out->aggregate ? rv_type_size(type, f->p->word)
                             : rv_scalar_arg_size(f, type);
  out->alignment = out->aggregate ? rv_type_alignment(type, f->p->word)
                                  : out->size;
  if (out->size <= 0) {
    out->size = 1;
  }
}

static const char *rv_callee_name(const IRInstruction *in) {
  return in->op == IR_OP_CALL && in->text ? in->text : "(indirect)";
}

static int rv_odd_size(const MtlcType *t) {
  size_t size = t->size;
  return size != 0 && size != 1 && size != 2 && size != 4 && size != 8;
}

static int rv_ir_arg_by_address(const MtlcType *t) {
  return t &&
         (t->kind == MTLC_TYPE_STRUCT || t->kind == MTLC_TYPE_TAGGED_ENUM) &&
         rv_odd_size(t);
}

static int rv_ir_return_by_pointer(const MtlcType *t) {
  return ir_type_crosses_calls_in_memory(t);
}

static int rv_check_types(RvFunc *f, const IRInstruction *in,
                          RvCallPlan *plan, const MtlcType *ret) {
  int k;
  for (k = 0; k < plan->count; k++) {
    if (rv_type_is_float(plan->types[k].type) ||
        plan->args[k].kind == IR_OPERAND_FLOAT) {
      return rv_fail(f, "argument %d of the call to '%s' is floating point",
                     k + 1, rv_callee_name(in));
    }
  }
  if (rv_type_is_float(ret)) {
    return rv_fail(f, "'%s' returns floating point", rv_callee_name(in));
  }
  rv_describe(f, ret, &plan->result);
  if (!ret || ret->kind == MTLC_TYPE_VOID) {
    plan->result.size = 0;
  }
  return 1;
}

static int rv_direct_types(RvFunc *f, const IRInstruction *in,
                           RvCallPlan *plan) {
  const IRModuleSymbol *callee = rv_module_function(f->p, in->text);
  const MtlcType *ret = callee && callee->return_type ? callee->return_type
                                                      : in->value_type;
  int k;
  plan->lead = 0;
  plan->count = (int)in->argument_count;
  plan->fixed = callee && callee->is_c_variadic ? (int)callee->param_count
                                                : plan->count;
  plan->args = in->arguments;
  for (k = 0; k < plan->count; k++) {
    rv_describe(f, rv_arg_type(f, in, (size_t)k), &plan->types[k]);
    plan->by_address[k] = 0;
  }
  return rv_check_types(f, in, plan, ret);
}

static int rv_indirect_slot(RvFunc *f, const IRInstruction *in,
                            const RvIndirectSig *sig, const RvCallPlan *plan,
                            int k, const MtlcType **out) {
  size_t slot = (size_t)(plan->lead + k);
  size_t param = (size_t)k - (sig->env ? 1u : 0u);
  *out = NULL;
  if (sig->env && k == 0) {
    *out = sig->env;
    return 1;
  }
  if (sig->params && (size_t)k < sig->count) {
    *out = sig->params[param];
    return 1;
  }
  if (in->argument_types && in->argument_types[slot]) {
    *out = in->argument_types[slot];
    return 1;
  }
  if (in->arguments[slot].kind == IR_OPERAND_INT) {
    return 1;
  }
  return rv_fail(f, "an indirect call passes argument %d through a pointer "
                    "whose type is not known, so its convention cannot be "
                    "chosen",
                 k + 1);
}

static int rv_indirect_types(RvFunc *f, const IRInstruction *in,
                             RvCallPlan *plan) {
  RvIndirectSig sig;
  const MtlcType *ret;
  int k;
  rv_indirect_signature(f, in, &sig);
  ret = in->value_type ? in->value_type : sig.ret;
  plan->lead = rv_ir_return_by_pointer(ret) ? 1 : 0;
  if ((int)in->argument_count < plan->lead ||
      (sig.known && in->c_variadic_fixed <= 0 &&
       in->argument_count != sig.count + (size_t)plan->lead) ||
      (in->c_variadic_fixed > 0 &&
       (int)in->argument_count < in->c_variadic_fixed - 1)) {
    return rv_fail(f, "an indirect call does not match its function type");
  }
  plan->count = (int)in->argument_count - plan->lead;
  plan->fixed = in->c_variadic_fixed > 0
                    ? in->c_variadic_fixed - 1 - plan->lead
                    : plan->count;
  plan->args = in->arguments + plan->lead;
  for (k = 0; k < plan->count; k++) {
    const MtlcType *t = NULL;
    if (!rv_indirect_slot(f, in, &sig, plan, k, &t)) {
      return 0;
    }
    rv_describe(f, t, &plan->types[k]);
    plan->by_address[k] = rv_ir_arg_by_address(t);
  }
  return rv_check_types(f, in, plan, ret);
}

static int rv_indirect_layout(RvFunc *f, const IRInstruction *in,
                              RvCallPlan *plan, int base) {
  unsigned char kinds[RV_MAX_ARGS + 1];
  const unsigned char *found;
  int k;
  found = rv_freg_call(f->p, in, in->argument_count, &plan->fresult);
  if (!found) {
    return rv_fail(f, "an indirect call has no recorded float convention");
  }
  memset(kinds, 0, sizeof(kinds));
  for (k = 0; k < plan->count; k++) {
    kinds[base + k] = found[plan->lead + k];
  }
  if (!rv_layout_kinds(f->p, plan->specs, kinds, plan->count + base,
                       plan->locs, &plan->stack_bytes)) {
    return rv_fail(f, "cannot lay out the arguments of an indirect call");
  }
  return 1;
}

int rv_call_plan(RvFunc *f, const IRInstruction *in, RvCallPlan *plan) {
  const char *callee;
  int k;
  int base;
  if (in->argument_count > RV_MAX_ARGS) {
    return rv_fail(f, "the call to '%s' passes more than %d arguments",
                   rv_callee_name(in), RV_MAX_ARGS);
  }
  if (in->op == IR_OP_CALL_INDIRECT ? !rv_indirect_types(f, in, plan)
                                     : !rv_direct_types(f, in, plan)) {
    return 0;
  }
  plan->sret = plan->result.aggregate &&
               riscv_return_in_memory(f->p->abi, plan->result.size);
  base = plan->sret ? 1 : 0;
  plan->specs[0].size = f->p->word;
  plan->specs[0].alignment = f->p->word;
  plan->specs[0].is_variadic = 0;
  plan->copy_bytes = 0;
  for (k = 0; k < plan->count; k++) {
    RiscvArgSpec *spec = &plan->specs[base + k];
    spec->size = plan->types[k].size;
    spec->alignment = plan->types[k].alignment;
    spec->is_variadic = k >= plan->fixed;
  }
  callee = in->op == IR_OP_CALL ? in->text : NULL;
  plan->fresult = rv_freg_result(f->p, callee);
  if (in->op == IR_OP_CALL_INDIRECT && rv_freg_indirect(f->p)) {
    if (!rv_indirect_layout(f, in, plan, base)) {
      return 0;
    }
  } else if (!rv_layout_args(f->p, callee, plan->specs, base, plan->count,
                             plan->locs, &plan->stack_bytes)) {
    return rv_fail(f, "cannot lay out the arguments of '%s'",
                   rv_callee_name(in));
  }
  for (k = 0; k < plan->count; k++) {
    plan->copy_offset[k] = plan->copy_bytes;
    if (plan->locs[base + k].by_reference) {
      plan->copy_bytes += rv_round(plan->types[k].size, 16);
    }
  }
  return 1;
}

int rv_call_stack_bytes(RvFunc *f, const IRInstruction *in, int *stack_bytes,
                        int *copy_bytes, int *result_buffer) {
  RvCallPlan *plan = malloc(sizeof(*plan));
  int ok;
  if (!plan) {
    return rv_fail(f, "out of memory planning a call");
  }
  ok = rv_call_plan(f, in, plan);
  if (ok) {
    *stack_bytes = plan->stack_bytes;
    *copy_bytes = plan->copy_bytes;
    *result_buffer = !plan->lead && plan->result.aggregate &&
                             plan->result.size > RV_SLOT
                         ? rv_round(plan->result.size, 16)
                         : 0;
  }
  free(plan);
  return ok;
}

int rv_call_writes_dest(RvFunc *f, const IRInstruction *in) {
  RvCallPlan *plan;
  int writes;
  if (rv_is_builtin_call(f->p, in)) {
    return rv_is_memory_builtin(f->p, in) || rv_hard_float(in) != NULL ||
           (f->p->object && rv_is_named(in, IR_SYSCALL_CALL_NAME));
  }
  plan = malloc(sizeof(*plan));
  if (!plan) {
    return rv_fail(f, "out of memory planning a call");
  }
  writes = rv_call_plan(f, in, plan) &&
           (plan->lead || plan->result.size != 0);
  free(plan);
  return writes;
}

int rv_arg_address(RvFunc *f, const RvCallPlan *plan, int k,
                          int rd) {
  if (plan->by_address[k]) {
    return rv_load_operand(f, &plan->args[k], rd);
  }
  return rv_operand_address(f, &plan->args[k], rd);
}

int rv_arg_copies(RvFunc *f, const RvCallPlan *plan, int base) {
  int k;
  for (k = 0; k < plan->count; k++) {
    int known = !plan->by_address[k] &&
                rv_operand_is_aggregate(f, &plan->args[k], NULL);
    if (!plan->locs[base + k].by_reference) {
      continue;
    }
    if (!rv_arg_address(f, plan, k, RV_Q) ||
        !rv_slot_address(f, RV_P, f->arg_copy + plan->copy_offset[k]) ||
        !rv_copy(f, plan->types[k].size,
                 known ? plan->types[k].alignment : 0)) {
      return 0;
    }
  }
  return 1;
}

static int rv_load_part(RvFunc *f, const RvCallPlan *plan, int k, int high,
                        int rd) {
  const RvArgType *t = &plan->types[k];
  int w = f->p->word;
  int low = t->size < w ? t->size : w;
  if (!rv_arg_address(f, plan, k, RV_P)) {
    return 0;
  }
  if (high) {
    return rv_load_bytes(f, rd, RV_P, w, t->size - w, t->alignment);
  }
  return rv_load_bytes(f, rd, RV_P, 0, low, t->alignment);
}

static int rv_load_arg(RvFunc *f, const RvCallPlan *plan, int k,
                       const RiscvArgLocation *loc, int rd) {
  const RvArgType *t = &plan->types[k];
  if (loc->by_reference) {
    return rv_slot_address(f, rd, f->arg_copy + plan->copy_offset[k]);
  }
  if (plan->args[k].kind == IR_OPERAND_STRING && rv_type_is_cstring(t->type)) {
    return rv_string_literal(f, &plan->args[k], 1, rd);
  }
  if (t->aggregate && (t->size > f->p->word || plan->by_address[k])) {
    return rv_load_part(f, plan, k, 0, rd);
  }
  return rv_load_operand(f, &plan->args[k], rd) &&
         (t->aggregate || rv_abi_extend(f, rd, t->type));
}

static int rv_stack_args(RvFunc *f, const RvCallPlan *plan, int base) {
  int k;
  int w = f->p->word;
  for (k = 0; k < plan->count; k++) {
    const RiscvArgLocation *loc = &plan->locs[base + k];
    const RvArgType *t = &plan->types[k];
    int ok = 1;
    if (loc->kind == RISCV_ARG_SPLIT_REGISTER_STACK) {
      ok = rv_load_part(f, plan, k, 1, RV_X) &&
           riscv_emit_store(f->e, rv_word_store(f), RV_X, RISCV_SP,
                            loc->stack_offset);
    } else if (loc->kind == RISCV_ARG_ON_STACK) {
      ok = rv_load_arg(f, plan, k, loc, RV_X) &&
           riscv_emit_store(f->e, rv_word_store(f), RV_X, RISCV_SP,
                            loc->stack_offset);
      if (ok && !loc->by_reference && t->aggregate && t->size > w) {
        ok = rv_load_part(f, plan, k, 1, RV_X) &&
             riscv_emit_store(f->e, rv_word_store(f), RV_X, RISCV_SP,
                              loc->stack_offset + w);
      }
    }
    if (!ok) {
      return 0;
    }
  }
  return 1;
}

static int rv_register_args(RvFunc *f, const RvCallPlan *plan, int base) {
  int k;
  for (k = 0; k < plan->count; k++) {
    const RiscvArgLocation *loc = &plan->locs[base + k];
    if (loc->kind == RISCV_ARG_ON_STACK) {
      continue;
    }
    if (loc->kind == RISCV_ARG_IN_FLOAT) {
      if (!rv_load_arg(f, plan, k, loc, RV_X) ||
          !riscv_emit_r(f->e,
                        loc->float_bits == 64 ? RISCV_OP_FMV_D_X
                                              : RISCV_OP_FMV_W_X,
                        loc->reg, RV_X, 0)) {
        return 0;
      }
      continue;
    }
    if (!rv_load_arg(f, plan, k, loc, loc->reg)) {
      return 0;
    }
    if (loc->kind == RISCV_ARG_IN_REGISTER_PAIR &&
        !rv_load_part(f, plan, k, 1, loc->reg_high)) {
      return 0;
    }
  }
  return 1;
}

const char *rv_absent_what(const char *tail) {
  static char what[64];
  size_t i;
  for (i = 0; tail[i] && i + 1 < sizeof(what); i++) {
    what[i] = tail[i] == '_' ? ' ' : tail[i];
  }
  what[i] = '\0';
  return what;
}

const char *rv_hosted_module(const IRFunction *fn,
                             const IRModuleSymbol *symbol, const char *name) {
  static char module[64];
  const char *file;
  const char *base;
  const char *dot;
  const char *found[2];
  char sibling[1024];
  FILE *probe;
  size_t n;
  if (mtlc_target()->os != MTLC_TARGET_OS_NONE || !fn || !symbol ||
      !symbol->is_extern || symbol->has_body ||
      strncmp(name, "mettle_", 7) == 0 ||
      riscv_ir_call_aliases(name, found, 2) > 0) {
    return NULL;
  }
  file = fn->location.filename;
  base = mettle_path_find(file, "/std/");
  if (!base || strpbrk(base + 5, "/\\")) {
    return NULL;
  }
  base += 5;
  dot = strchr(base, '.');
  if (!dot || strcmp(dot, ".mettle") != 0 ||
      (size_t)(dot - base) >= sizeof(module)) {
    return NULL;
  }
  n = (size_t)(dot - file);
  if (n + 14 >= sizeof(sibling)) {
    return NULL;
  }
  memcpy(sibling, file, n);
  memcpy(sibling + n, ".linux.mettle", 14);
  probe = fopen(sibling, "r");
  if (!probe) {
    return NULL;
  }
  fclose(probe);
  memcpy(module, base, (size_t)(dot - base));
  module[dot - base] = '\0';
  return module;
}

int rv_emit_transfer(RvFunc *f, const IRInstruction *in) {
  RvFnInfo *info;
  const IRModuleSymbol *symbol;
  const char *name;
  if (in->op == IR_OP_CALL_INDIRECT) {
    return rv_load_operand(f, &in->lhs, RV_Y) &&
           riscv_emit_i(f->e, RISCV_OP_JALR, RISCV_RA, RV_Y, 0);
  }
  if (!in->text) {
    return rv_fail(f, "a call has no callee");
  }
  info = rv_find_fn(f->p, in->text);
  if (info && info->label >= 0) {
    return riscv_emit_call(f->e, info->label);
  }
  if (riscv_vector_call(in->text)) {
    return riscv_vector_call_emit(f->e, f->p->xlen, in->text);
  }
  symbol = rv_module_function(f->p, in->text);
  name = symbol ? rv_link_name(symbol) : in->text;
  if (strncmp(name, "mettle_bare_absent_", 19) == 0) {
    return rv_fail(f, "riscv%d-none has no %s: a bare program runs alone, "
                      "with no operating system",
                   f->p->xlen, rv_absent_what(name + 19));
  }
  if (strncmp(name, "mettle_linux_absent_", 20) == 0) {
    return rv_fail(f, "riscv%d-linux has no %s: it is a development feature "
                      "of the x86-64 and AArch64 builds",
                   f->p->xlen, rv_absent_what(name + 20));
  }
  if (rv_hosted_module(f->fn, symbol, name)) {
    return rv_fail(f, "riscv%d-none has no std/%s: it calls '%s', which an "
                      "operating system provides, and a bare program runs "
                      "alone",
                   f->p->xlen, rv_hosted_module(f->fn, symbol, name), name);
  }
  if (strcmp(name, "mettle_board_exit") == 0 && f->fn && f->fn->name &&
      strcmp(f->fn->name, "mettle_bare_abort") == 0) {
    return riscv_emit_fixed(f->e, RISCV_OP_EBREAK);
  }
  if (strncmp(name, "mettle_board_", 13) == 0) {
    return rv_fail(f, "'%s' is provided by a board, and none was named; "
                      "add --board <name> (qemu-virt for QEMU's virt "
                      "machine)",
                   name);
  }
  return riscv_emit_symbol_call(f->e, name);
}

int rv_take_lead_result(RvFunc *f, const IRInstruction *in,
                               const RvCallPlan *plan) {
  const RvArgType *r = &plan->result;
  int w = f->p->word;
  if (!rv_load_operand(f, &in->arguments[0], RV_P)) {
    return 0;
  }
  if (!plan->sret &&
      (!rv_store_bytes(f, RISCV_A0, RV_P, 0, r->size < w ? r->size : w,
                       r->alignment) ||
       (r->size > w && !rv_store_bytes(f, RISCV_A1, RV_P, w, r->size - w,
                                       r->alignment)))) {
    return 0;
  }
  return rv_store_dest(f, &in->dest, RV_P);
}

static int rv_take_result(RvFunc *f, const IRInstruction *in,
                          const RvCallPlan *plan, size_t index) {
  const RvArgType *r = &plan->result;
  int w = f->p->word;
  if (plan->lead && r->size > w) {
    return rv_take_lead_result(f, in, plan);
  }
  if (in->dest.kind == IR_OPERAND_NONE || r->size == 0) {
    return 1;
  }
  if (plan->fresult &&
      !riscv_emit_r(f->e,
                    plan->fresult == 64 ? RISCV_OP_FMV_X_D : RISCV_OP_FMV_X_W,
                    RISCV_A0, 10, 0)) {
    return 0;
  }
  if (!r->aggregate) {
    return rv_canonicalize_type(f, RISCV_A0, r->type) &&
           rv_store_dest(f, &in->dest, RISCV_A0);
  }
  if (r->size <= w) {
    return rv_store_dest(f, &in->dest, RISCV_A0);
  }
  if (!plan->sret &&
      (!riscv_emit_store(f->e, rv_word_store(f), RISCV_A0, RISCV_S0,
                         f->call_buffer[index]) ||
       !riscv_emit_store(f->e, rv_word_store(f), RISCV_A1, RISCV_S0,
                         f->call_buffer[index] + w))) {
    return 0;
  }
  return rv_slot_address(f, RV_X, f->call_buffer[index]) &&
         rv_store_dest(f, &in->dest, RV_X);
}

int rv_result_pointer(RvFunc *f, const IRInstruction *in,
                             const RvCallPlan *plan, size_t index) {
  if (!plan->sret) {
    return 1;
  }
  if (plan->lead) {
    return rv_load_operand(f, &in->arguments[0], RISCV_A0);
  }
  return rv_slot_address(f, RISCV_A0, f->call_buffer[index]);
}

int rv_check_label(const RvProgram *p, const char *name) {
  RvFnInfo *info = rv_is_check_routine(name) ? rv_find_fn(p, name) : NULL;
  return info ? info->label : -1;
}

int rv_check_jump(RiscvEmit *e, int label) {
  if (riscv_image_crash()) {
    return riscv_emit_link_call(e, RISCV_T0, label);
  }
  return riscv_emit_jump(e, label);
}

static int rv_trap_kind(const IRInstruction *in) {
  if (in->text && strcmp(in->text, RV_CHECK_NULL) == 0) {
    return 1;
  }
  if (in->text && strcmp(in->text, RV_CHECK_BOUNDS) == 0) {
    return 2;
  }
  if (in->text && strcmp(in->text, RV_CHECK_DIVIDE) == 0) {
    return 5;
  }
  return 3;
}

static int rv_trap(RvFunc *f, const IRInstruction *in) {
  int label = rv_check_label(f->p, in->text);
  if (label >= 0) {
    return rv_check_jump(f->e, label);
  }
  if (riscv_image_check_trap() &&
      !riscv_emit_load_imm(f->e, RISCV_T1, rv_trap_kind(in))) {
    return 0;
  }
  return riscv_emit_fixed(f->e, RISCV_OP_EBREAK);
}

static int rv_byte_loop(RvFunc *f, int copy) {
  int loop = riscv_new_label(f->e);
  int done = riscv_new_label(f->e);
  RiscvEmit *e = f->e;
  return riscv_bind_label(e, loop) &&
         riscv_emit_branch(e, RISCV_OP_BEQ, RV_X, RISCV_ZERO, done) &&
         (!copy || riscv_emit_load(e, RISCV_OP_LBU, RV_AUX, RV_Q, 0)) &&
         riscv_emit_store(e, RISCV_OP_SB, RV_AUX, RV_P, 0) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RV_P, RV_P, 1) &&
         (!copy || riscv_emit_i(e, RISCV_OP_ADDI, RV_Q, RV_Q, 1)) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RV_X, RV_X, -1) &&
         riscv_emit_jump(e, loop) && riscv_bind_label(e, done);
}

static int rv_byte_loop_down(RvFunc *f) {
  int loop = riscv_new_label(f->e);
  int done = riscv_new_label(f->e);
  RiscvEmit *e = f->e;
  return riscv_emit_r(e, RISCV_OP_ADD, RV_P, RV_P, RV_X) &&
         riscv_emit_r(e, RISCV_OP_ADD, RV_Q, RV_Q, RV_X) &&
         riscv_bind_label(e, loop) &&
         riscv_emit_branch(e, RISCV_OP_BEQ, RV_X, RISCV_ZERO, done) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RV_P, RV_P, -1) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RV_Q, RV_Q, -1) &&
         riscv_emit_load(e, RISCV_OP_LBU, RV_AUX, RV_Q, 0) &&
         riscv_emit_store(e, RISCV_OP_SB, RV_AUX, RV_P, 0) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RV_X, RV_X, -1) &&
         riscv_emit_jump(e, loop) && riscv_bind_label(e, done);
}

static int rv_memory_builtin(RvFunc *f, const IRInstruction *in) {
  int ok;
  int forward = riscv_new_label(f->e);
  int done = riscv_new_label(f->e);
  ok = rv_load_operand(f, &in->arguments[0], RV_P) &&
       rv_load_operand(f, &in->arguments[1],
                       rv_is_named(in, "memset") ? RV_AUX : RV_Q) &&
       rv_load_operand(f, &in->arguments[2], RV_X);
  if (!ok) {
    return 0;
  }
  if (rv_is_named(in, "memset")) {
    ok = rv_byte_loop(f, 0);
  } else if (rv_is_named(in, "memcpy")) {
    ok = rv_byte_loop(f, 1);
  } else {
    ok = riscv_emit_branch(f->e, RISCV_OP_BLTU, RV_P, RV_Q, forward) &&
         rv_byte_loop_down(f) && riscv_emit_jump(f->e, done) &&
         riscv_bind_label(f->e, forward) && rv_byte_loop(f, 1) &&
         riscv_bind_label(f->e, done);
  }
  return ok && rv_load_operand(f, &in->arguments[0], RV_X) &&
         rv_store_dest(f, &in->dest, RV_X);
}

static int rv_syscall(RvFunc *f, const IRInstruction *in) {
  static const int regs[] = {RISCV_A0, RISCV_A1, RISCV_A2,
                             RISCV_A3, RISCV_A4, RISCV_A5};
  size_t k;
  if (!f->p->object) {
    return rv_fail(f, "system calls need an operating system; riscv%d-none "
                      "has none",
                   f->p->xlen);
  }
  if (in->argument_count < 1 ||
      in->argument_count > 1 + sizeof(regs) / sizeof(regs[0])) {
    return rv_fail(f, "a system call takes its number and at most six "
                      "arguments");
  }
  for (k = 1; k < in->argument_count; k++) {
    if (!rv_load_operand(f, &in->arguments[k], regs[k - 1])) {
      return 0;
    }
  }
  if (!rv_load_operand(f, &in->arguments[0], RISCV_A7) ||
      !riscv_emit_fixed(f->e, RISCV_OP_ECALL)) {
    return 0;
  }
  if (rv_split(f->p)) {
    return rv_pair_high(f, RISCV_A0, RISCV_A1, 0) &&
           rv_pair_store(f, &in->dest, RISCV_A0, RISCV_A1);
  }
  return rv_store_dest(f, &in->dest, RISCV_A0);
}

int rv_builtin(RvFunc *f, const IRInstruction *in) {
  if (rv_hard_float(in)) {
    return rv_hard_float_lower(f, in);
  }
  if (rv_is_trap(in)) {
    return rv_trap(f, in);
  }
  if (rv_is_named(in, IR_SYSCALL_CALL_NAME)) {
    return rv_syscall(f, in);
  }
  return rv_memory_builtin(f, in);
}

int rv_lower_call(RvFunc *f, const IRInstruction *in, size_t index) {
  RvCallPlan *plan;
  int base;
  int ok;
  if (rv_is_builtin_call(f->p, in)) {
    return rv_builtin(f, in);
  }
  plan = malloc(sizeof(*plan));
  if (!plan) {
    return rv_fail(f, "out of memory planning a call");
  }
  ok = rv_call_plan(f, in, plan);
  base = plan->sret ? 1 : 0;
  ok = ok && rv_arg_copies(f, plan, base) && rv_stack_args(f, plan, base) &&
       rv_register_args(f, plan, base) &&
       rv_result_pointer(f, in, plan, index) && rv_emit_transfer(f, in) &&
       rv_take_result(f, in, plan, index);
  free(plan);
  return ok;
}

int rv_lower_return(RvFunc *f, const IRInstruction *in) {
  const MtlcType *t = f->return_type;
  int w = f->p->word;
  int size = rv_type_size(t, w);
  int fresult = rv_freg_result(f->p, f->fn->name);
  int ok = 1;
  if (in->lhs.kind != IR_OPERAND_NONE) {
    if (fresult) {
      ok = rv_load_operand(f, &in->lhs, RISCV_A0) &&
           riscv_emit_r(f->e,
                        fresult == 64 ? RISCV_OP_FMV_D_X : RISCV_OP_FMV_W_X,
                        10, RISCV_A0, 0);
    } else if (!rv_type_is_aggregate(t)) {
      ok = rv_load_operand(f, &in->lhs, RISCV_A0) &&
           rv_canonicalize_type(f, RISCV_A0, t) &&
           rv_abi_extend(f, RISCV_A0, t);
    } else if (f->sret_slot) {
      ok = rv_operand_address(f, &in->lhs, RV_Q) &&
           riscv_emit_load(f->e, rv_word_load(f), RV_P, RISCV_S0,
                           f->sret_slot) &&
           rv_copy(f, size,
                   rv_operand_is_aggregate(f, &in->lhs, NULL)
                       ? rv_type_alignment(t, w)
                       : 0) &&
           riscv_emit_load(f->e, rv_word_load(f), RISCV_A0, RISCV_S0,
                           f->sret_slot);
    } else if (size > w) {
      ok = rv_operand_address(f, &in->lhs, RV_P) &&
           rv_load_bytes(f, RISCV_A0, RV_P, 0, w, rv_type_alignment(t, w)) &&
           rv_load_bytes(f, RISCV_A1, RV_P, w, size - w,
                         rv_type_alignment(t, w));
    } else {
      ok = rv_load_operand(f, &in->lhs, RISCV_A0);
    }
  }
  return ok && riscv_emit_jump(f->e, f->epilogue);
}

static int rv_store_param(RvFunc *f, const RvValue *v, int reg) {
  IROperand op;
  memset(&op, 0, sizeof(op));
  op.kind = IR_OPERAND_SYMBOL;
  op.name = (char *)v->name;
  return rv_store_dest(f, &op, reg);
}

static int rv_home_wide_param(RvFunc *f, const RvValue *v,
                              const RiscvArgLocation *loc) {
  switch (loc->kind) {
  case RISCV_ARG_ON_STACK:
    return riscv_emit_load(f->e, RISCV_OP_LW, v->home, RISCV_S0,
                           loc->stack_offset) &&
           riscv_emit_load(f->e, RISCV_OP_LW, v->home_hi, RISCV_S0,
                           loc->stack_offset + 4);
  case RISCV_ARG_IN_REGISTER_PAIR:
    return rv_move(f, v->home, loc->reg) &&
           rv_move(f, v->home_hi, loc->reg_high);
  case RISCV_ARG_SPLIT_REGISTER_STACK:
    return rv_move(f, v->home, loc->reg) &&
           riscv_emit_load(f->e, RISCV_OP_LW, v->home_hi, RISCV_S0,
                           loc->stack_offset);
  default:
    return rv_move(f, v->home, loc->reg);
  }
}

static int rv_home_one(RvFunc *f, RvValue *v, const RiscvArgLocation *loc,
                       const RvArgType *t) {
  int w = f->p->word;
  RiscvOp ld = rv_word_load(f);
  RiscvOp sd = rv_word_store(f);
  if (loc->by_reference) {
    int from = loc->kind == RISCV_ARG_ON_STACK ? RV_Q : loc->reg;
    return (loc->kind != RISCV_ARG_ON_STACK ||
            riscv_emit_load(f->e, ld, RV_Q, RISCV_S0, loc->stack_offset)) &&
           (from == RV_Q || riscv_emit_i(f->e, RISCV_OP_ADDI, RV_Q, from, 0)) &&
           rv_slot_address(f, RV_P, v->offset) &&
           rv_copy(f, t->size, t->alignment);
  }
  if (loc->kind == RISCV_ARG_IN_FLOAT && loc->float_bits == 64 && w == 4) {
    RiscvArgLocation pair = *loc;
    pair.kind = RISCV_ARG_IN_REGISTER_PAIR;
    pair.reg = RV_X;
    pair.reg_high = RV_Y;
    return rv_pair_from_float(f, loc->reg, RV_X, RV_Y) &&
           rv_home_one(f, v, &pair, t);
  }
  if (loc->kind == RISCV_ARG_IN_FLOAT) {
    return riscv_emit_r(f->e,
                        loc->float_bits == 64 ? RISCV_OP_FMV_X_D
                                              : RISCV_OP_FMV_X_W,
                        RV_X, loc->reg, 0) &&
           rv_store_param(f, v, RV_X);
  }
  if (!t->aggregate && t->size <= w) {
    int reg = loc->reg;
    if (loc->kind == RISCV_ARG_ON_STACK) {
      reg = RV_X;
      if (!riscv_emit_load(f->e, ld, RV_X, RISCV_S0, loc->stack_offset)) {
        return 0;
      }
    }
    return rv_store_param(f, v, reg);
  }
  if (v->home) {
    return rv_home_wide_param(f, v, loc);
  }
  if (loc->kind == RISCV_ARG_ON_STACK) {
    int k;
    for (k = 0; k * w < t->size; k++) {
      if (!riscv_emit_load(f->e, ld, RV_X, RISCV_S0,
                           loc->stack_offset + k * w) ||
          !riscv_emit_store(f->e, sd, RV_X, RISCV_S0, v->offset + k * w)) {
        return 0;
      }
    }
    return 1;
  }
  if (!riscv_emit_store(f->e, sd, loc->reg, RISCV_S0, v->offset)) {
    return 0;
  }
  if (loc->kind == RISCV_ARG_IN_REGISTER_PAIR) {
    return riscv_emit_store(f->e, sd, loc->reg_high, RISCV_S0, v->offset + w);
  }
  if (loc->kind == RISCV_ARG_SPLIT_REGISTER_STACK) {
    return riscv_emit_load(f->e, ld, RV_X, RISCV_S0, loc->stack_offset) &&
           riscv_emit_store(f->e, sd, RV_X, RISCV_S0, v->offset + w);
  }
  return 1;
}

int rv_home_parameters(RvFunc *f) {
  size_t count = f->fn->parameter_count;
  int base = f->sret_slot ? 1 : 0;
  RiscvArgSpec *specs;
  RiscvArgLocation *locs;
  RvArgType *types;
  size_t k;
  int ok = 1;
  specs = calloc(count + 1, sizeof(*specs));
  locs = calloc(count + 1, sizeof(*locs));
  types = calloc(count + 1, sizeof(*types));
  if (!specs || !locs || !types) {
    free(specs);
    free(locs);
    free(types);
    return rv_fail(f, "out of memory homing parameters");
  }
  specs[0].size = f->p->word;
  specs[0].alignment = f->p->word;
  for (k = 0; k < count && ok; k++) {
    RvValue *v = rv_value(f, f->fn->parameter_names[k]);
    if (rv_type_is_float(v->type)) {
      ok = rv_fail(f, "parameter '%s' is floating point", v->name);
    }
    rv_describe(f, v->type, &types[k]);
    specs[base + k].size = types[k].size;
    specs[base + k].alignment = types[k].alignment;
  }
  if (ok && !rv_layout_args(f->p, f->fn->name, specs, base, (int)count, locs,
                            NULL)) {
    ok = rv_fail(f, "cannot lay out its parameters");
  }
  if (ok && base) {
    ok = riscv_emit_store(f->e, rv_word_store(f), RISCV_A0, RISCV_S0,
                          f->sret_slot);
  }
  for (k = 0; k < count && ok; k++) {
    ok = rv_home_one(f, rv_value(f, f->fn->parameter_names[k]),
                     &locs[base + k], &types[k]);
  }
  free(specs);
  free(locs);
  free(types);
  return ok;
}
