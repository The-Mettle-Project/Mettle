#include "codegen/binary/mir.h"
#include "codegen/binary/mir_machine.h"
#include "ir/ir_machine.h"

extern MTLC_THREAD_LOCAL long long mir_encode_last_spills;
#include "codegen/binary/strength_rules.h"
#include "codegen/target.h"

#include "codegen/binary/mir_annotate.h"
#include "common.h"
#include "ir/ir_optimize.h"
#include "compiler/compiler_context.h"
#include "compiler/compiler_crash.h"
#include "compiler/function_jobs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *mir_function_filename(const IRFunction *fn) {
  return fn ? fn->location.filename : NULL;
}

static MTLC_THREAD_LOCAL size_t g_mir_gate_fn_size = 0;

static int mir_env_trace(void) {
  static MTLC_THREAD_LOCAL int cached = -1;
  if (cached < 0) {
    cached = mettle_env_flag("METTLE_MIR_TRACE");
  }
  return cached;
}

static MTLC_THREAD_LOCAL int g_mir_gate_reported = 0;

static const char *mir_operand_kind_name(int kind);

static const char *mir_bail_kind(const char *reason, int kind) {
  static MTLC_THREAD_LOCAL char joined[64];
  snprintf(joined, sizeof(joined), "%s:%s", reason, mir_operand_kind_name(kind));
  return joined;
}

static MTLC_THREAD_LOCAL char g_mir_last_bail[64];

static int mir_trace_bail(const IRFunction *fn, const char *reason) {
  g_mir_gate_reported = 1;
  snprintf(g_mir_last_bail, sizeof(g_mir_last_bail), "%s",
           reason ? reason : "?");
  if (mir_env_trace()) {
    fprintf(stderr, "MIR-BAIL\t%s\t%s\n", reason,
            (fn && fn->name) ? fn->name : "?");
  }
  if (ir_explain_enabled() && fn && fn->name) {
    ir_explain_backend_function(fn->name, mir_function_filename(fn), 0, reason,
                                g_mir_gate_fn_size);
    if (ir_machine_collecting()) {
      ir_machine_note_backend(fn->name, mir_function_filename(fn),
                              (long long)g_mir_gate_fn_size, 0);
    }
  }
  return 0;
}

extern MTLC_THREAD_LOCAL const char *g_mir_ra_trace_name;

static const IROperand *mir_instruction_operand_at(const IRInstruction *in,
                                                   int index) {
  if (index == 0) {
    return &in->dest;
  }
  if (index == 1) {
    return &in->lhs;
  }
  if (index == 2) {
    return &in->rhs;
  }
  size_t a = (size_t)(index - 3);
  if (in->arguments && a < in->argument_count) {
    return &in->arguments[a];
  }
  return NULL;
}

static int mir_kernel_slot_estimate(const IRInstruction *in) {
  int slots = 0;
  for (int k = 0;; k++) {
    const IROperand *op = mir_instruction_operand_at(in, k);
    if (!op) {
      break;
    }
    switch (op->kind) {
    case IR_OPERAND_TEMP:
    case IR_OPERAND_SYMBOL:
      slots++;
      break;
    case IR_OPERAND_NONE:
    case IR_OPERAND_INT:
    case IR_OPERAND_FLOAT:
    case IR_OPERAND_STRING:
      break;
    default:
      return -1;
    }
  }
  return slots;
}

static int mir_name_is_global_variable(CodeGenerator *g, const char *name) {
  if (!g || !g->ir_program || !name) {
    return 0;
  }
  const CgSym *s = code_generator_lookup_symbol(g, name);
  return s && s->kind == CG_SYM_VARIABLE && s->scope &&
         s->scope->type == CG_SCOPE_GLOBAL;
}

static int mir_global_address_escapes_via_initializer(CodeGenerator *g,
                                                      const char *name) {
  if (!g || !g->ir_program || !name) {
    return 0;
  }
  const IRProgram *p = g->ir_program;
  for (size_t i = 0; i < p->module_symbol_count; i++) {
    const IRModuleSymbol *s = &p->module_symbols[i];
    if (s->init_symbol_ref && strcmp(s->init_symbol_ref, name) == 0) {
      return 1;
    }
    for (size_t r = 0; r < s->init_reloc_count; r++) {
      if (s->init_relocs[r].symbol &&
          strcmp(s->init_relocs[r].symbol, name) == 0) {
        return 1;
      }
    }
  }
  return 0;
}

static int mir_global_address_taken_in_module(CodeGenerator *g,
                                              const char *name) {
  if (!g || !g->ir_program) {
    return 0;
  }
  return ir_program_global_address_taken(g->ir_program, name);
}

static int mir_global_is_volatile(CodeGenerator *g, const char *name) {
  const IRModuleSymbol *s = NULL;
  if (!g || !g->ir_program || !name) {
    return 0;
  }
  s = ir_program_lookup_symbol(g->ir_program, name);
  return s && s->is_volatile;
}

static const MtlcType *mir_local_or_param_type(CodeGenerator *g,
                                         const IRFunction *ir_function,
                                         const char *name, int *is_param_out);

static int mir_operand_is_cstring_home(CodeGenerator *g,
                                       const IRFunction *ir_function,
                                       const IROperand *op) {
  if (!op || !op->name ||
      (op->kind != IR_OPERAND_SYMBOL && op->kind != IR_OPERAND_TEMP)) {
    return 0;
  }
  return code_generator_binary_type_is_cstring(
      mir_local_or_param_type(g, ir_function, op->name, NULL));
}

static int mir_name_is_global_scalar(CodeGenerator *g, const char *name) {
  if (!mir_name_is_global_variable(g, name)) {
    return 0;
  }
  if (mir_global_is_volatile(g, name)) {
    return 0;
  }
  return code_generator_binary_symbol_is_scalar_accessible(g, name);
}

typedef struct {
  const char *name;
  int is_temp;
  MirVregId vreg;
} MirNameEntry;

typedef struct {
  MirNameEntry *items;
  size_t count;
  size_t capacity;
  size_t *buckets;
  size_t bucket_count;
} MirNameMap;

static void mir_name_map_destroy(MirNameMap *m) {
  free(m->items);
  free(m->buckets);
  m->items = NULL;
  m->buckets = NULL;
  m->count = m->capacity = m->bucket_count = 0;
}

static size_t mir_name_map_hash(const char *name, int is_temp) {
  size_t h = mettle_fnv1a_hash(name);
  return h ^ (is_temp ? 0x9e3779b97f4a7c15ull : 0);
}

static int mir_name_map_reindex(MirNameMap *m, size_t min_buckets) {
  size_t nb = 64;
  while (nb < min_buckets) {
    nb *= 2;
  }
  size_t *fresh = (size_t *)calloc(nb, sizeof(size_t));
  if (!fresh) {
    return 0;
  }
  for (size_t i = 0; i < m->count; i++) {
    size_t b = mir_name_map_hash(m->items[i].name, m->items[i].is_temp) &
               (nb - 1);
    while (fresh[b]) {
      b = (b + 1) & (nb - 1);
    }
    fresh[b] = i + 1;
  }
  free(m->buckets);
  m->buckets = fresh;
  m->bucket_count = nb;
  return 1;
}

static MirVregId mir_name_map_get_or_add(MirNameMap *m, MirFunction *fn,
                                         const char *name, int is_temp,
                                         MirRegClass rclass, int width) {
  if (m->bucket_count && m->count * 4 < m->bucket_count * 3) {
    size_t b = mir_name_map_hash(name, is_temp) & (m->bucket_count - 1);
    while (m->buckets[b]) {
      const MirNameEntry *e = &m->items[m->buckets[b] - 1];
      if (e->is_temp == is_temp && strcmp(e->name, name) == 0) {
        return e->vreg;
      }
      b = (b + 1) & (m->bucket_count - 1);
    }
  } else {
    for (size_t i = 0; i < m->count; i++) {
      if (m->items[i].is_temp == is_temp &&
          strcmp(m->items[i].name, name) == 0) {
        return m->items[i].vreg;
      }
    }
  }
  if (m->count >= m->capacity) {
    size_t nc = m->capacity ? m->capacity * 2 : 16;
    MirNameEntry *grown =
        (MirNameEntry *)realloc(m->items, nc * sizeof(MirNameEntry));
    if (!grown) {
      fn->has_error = 1;
      return MIR_VREG_NONE;
    }
    m->items = grown;
    m->capacity = nc;
  }
  MirVregId v = mir_new_vreg(fn, rclass, width);
  if (v == MIR_VREG_NONE) {
    return MIR_VREG_NONE;
  }
  fn->vregs[v].may_read_undefined = is_temp ? 0 : 1;
  m->items[m->count].name = name;
  m->items[m->count].is_temp = is_temp;
  m->items[m->count].vreg = v;
  m->count++;
  if ((m->count + 1) * 4 >= m->bucket_count * 3) {
    if (!mir_name_map_reindex(m, (m->count + 1) * 2)) {
      fn->has_error = 1;
      return MIR_VREG_NONE;
    }
  } else {
    size_t b = mir_name_map_hash(name, is_temp) & (m->bucket_count - 1);
    while (m->buckets[b]) {
      b = (b + 1) & (m->bucket_count - 1);
    }
    m->buckets[b] = m->count;
  }
  return v;
}

static int mir_name_map_has(const MirNameMap *m, const char *name) {
  if (m->bucket_count) {
    size_t b = mir_name_map_hash(name, 0) & (m->bucket_count - 1);
    while (m->buckets[b]) {
      const MirNameEntry *e = &m->items[m->buckets[b] - 1];
      if (!e->is_temp && strcmp(e->name, name) == 0) {
        return 1;
      }
      b = (b + 1) & (m->bucket_count - 1);
    }
    return 0;
  }
  for (size_t i = 0; i < m->count; i++) {
    if (!m->items[i].is_temp && strcmp(m->items[i].name, name) == 0) {
      return 1;
    }
  }
  return 0;
}

typedef struct {
  const char **names;
  size_t count;
  const char **all;
  size_t all_count;
  const char **at;
  size_t at_count;
  const unsigned long long *dirty;
  const unsigned long long *dirty_always;
  unsigned long long through;
  int through_all;
  unsigned long long shadowed;
  MirVregId shadow[64];
  const char **uncached;
  size_t uncached_mask;
} MirGlobalWriteback;

static int mir_global_is_uncached(const MirGlobalWriteback *wb,
                                  const char *name) {
  size_t slot;
  if (!wb || !wb->uncached) {
    return 0;
  }
  slot = (size_t)mettle_fnv1a_hash(name) & wb->uncached_mask;
  while (wb->uncached[slot]) {
    if (strcmp(wb->uncached[slot], name) == 0) {
      return 1;
    }
    slot = (slot + 1) & wb->uncached_mask;
  }
  return 0;
}

static MirOperand mir_value_operand(MirFunction *fn, CodeGenerator *g,
                                    BinaryFunctionContext *ctx, MirNameMap *map,
                                    const IROperand *op) {
  switch (op->kind) {
  case IR_OPERAND_TEMP:
  case IR_OPERAND_SYMBOL: {
    int fb = code_generator_binary_operand_float_bits(g, ctx, op);
    MirRegClass rc = fb ? MIR_RC_XMM : MIR_RC_GP;
    int w = fb ? fb / 8 : 8;
    MirVregId v = mir_name_map_get_or_add(map, fn, op->name,
                                          op->kind == IR_OPERAND_TEMP, rc, w);
    return mir_op_vreg(v);
  }
  case IR_OPERAND_INT:
    return mir_op_imm(op->int_value);
  case IR_OPERAND_FLOAT: {
    int fb = op->float_bits == 32 ? 32 : 64;
    uint64_t bits;
    if (fb == 32) {
      float fv = (float)op->float_value;
      uint32_t u;
      memcpy(&u, &fv, sizeof(u));
      bits = u;
    } else {
      double dv = op->float_value;
      uint64_t u;
      memcpy(&u, &dv, sizeof(u));
      bits = u;
    }
    return mir_op_fimm(bits);
  }
  default:
    fn->has_error = 1;
    return mir_op_none();
  }
}

static MirOperand mir_gp_value_operand(MirFunction *fn, CodeGenerator *g,
                                       BinaryFunctionContext *ctx,
                                       MirNameMap *map, const IROperand *op) {
  if (op->kind == IR_OPERAND_FLOAT) {
    if (op->float_bits == 32) {
      float single = (float)op->float_value;
      uint32_t single_bits;
      memcpy(&single_bits, &single, sizeof(single_bits));
      return mir_op_imm((long long)(unsigned long long)single_bits);
    }
    double wide = op->float_value;
    uint64_t wide_bits;
    memcpy(&wide_bits, &wide, sizeof(wide_bits));
    return mir_op_imm((long long)wide_bits);
  }
  return mir_value_operand(fn, g, ctx, map, op);
}

static int mir_setcc_opcode(const char *op, int is_unsigned, unsigned char *out) {
  return binary_semantics_condition_code(op, is_unsigned, out);
}

static int mir_is_comparison(const char *op) {
  return binary_semantics_is_comparison(op);
}

static int mir_false_jcc(const char *op, int is_unsigned, unsigned char *out) {
  if (strcmp(op, "==") == 0) { *out = 0x85; return 1; }
  if (strcmp(op, "!=") == 0) { *out = 0x84; return 1; }
  if (strcmp(op, "<") == 0)  { *out = is_unsigned ? 0x83 : 0x8D; return 1; }
  if (strcmp(op, "<=") == 0) { *out = is_unsigned ? 0x87 : 0x8F; return 1; }
  if (strcmp(op, ">") == 0)  { *out = is_unsigned ? 0x86 : 0x8E; return 1; }
  if (strcmp(op, ">=") == 0) { *out = is_unsigned ? 0x82 : 0x8C; return 1; }
  return 0;
}

static int mir_float_cmp_info(const char *op, int fused, int *swap,
                              unsigned char *cc) {
  if (strcmp(op, ">") == 0)  { *swap = 0; *cc = fused ? 0x86 : 0x97; return 1; }
  if (strcmp(op, ">=") == 0) { *swap = 0; *cc = fused ? 0x82 : 0x93; return 1; }
  if (strcmp(op, "<") == 0)  { *swap = 1; *cc = fused ? 0x86 : 0x97; return 1; }
  if (strcmp(op, "<=") == 0) { *swap = 1; *cc = fused ? 0x82 : 0x93; return 1; }
  if (strcmp(op, "==") == 0) { *swap = 0; *cc = fused ? 0x85 : 0x94; return 1; }
  if (strcmp(op, "!=") == 0) { *swap = 0; *cc = fused ? 0x84 : 0x95; return 1; }
  return 0;
}

static int mir_float_arith_opcode(const char *op, MirOpcode *out) {
  if (strcmp(op, "+") == 0) { *out = MIR_FADD; return 1; }
  if (strcmp(op, "-") == 0) { *out = MIR_FSUB; return 1; }
  if (strcmp(op, "*") == 0) { *out = MIR_FMUL; return 1; }
  if (strcmp(op, "/") == 0) { *out = MIR_FDIV; return 1; }
  return 0;
}

static int mir_arith_opcode(const char *op, MirOpcode *out) {
  if (strcmp(op, "+") == 0)  { *out = MIR_ADD; return 1; }
  if (strcmp(op, "-") == 0)  { *out = MIR_SUB; return 1; }
  if (strcmp(op, "*") == 0)  { *out = MIR_IMUL; return 1; }
  if (strcmp(op, "&") == 0)  { *out = MIR_AND; return 1; }
  if (strcmp(op, "|") == 0)  { *out = MIR_OR; return 1; }
  if (strcmp(op, "^") == 0)  { *out = MIR_XOR; return 1; }
  if (strcmp(op, "<<") == 0) { *out = MIR_SHL; return 1; }
  if (strcmp(op, ">>") == 0) { *out = MIR_SHR; return 1; }
  return 0;
}

static int mir_ir_operand_equal(const IROperand *a, const IROperand *b) {
  if (a->kind != b->kind) {
    return 0;
  }
  switch (a->kind) {
  case IR_OPERAND_TEMP:
  case IR_OPERAND_SYMBOL:
    return a->name && b->name && strcmp(a->name, b->name) == 0;
  case IR_OPERAND_INT:
    return a->int_value == b->int_value;
  default:
    return 0;
  }
}

static int mir_operand_is_unsigned(CodeGenerator *g, BinaryFunctionContext *ctx,
                                   const IROperand *op) {
  const MtlcType *t = code_generator_binary_get_operand_type_in_context(g, ctx, op);
  if (!t) {
    return 0;
  }
  return !code_generator_binary_resolved_type_is_signed_integer(t);
}

static int mir_cmp_operand_width(CodeGenerator *g, BinaryFunctionContext *ctx,
                                 const IROperand *op) {
  if (op->kind == IR_OPERAND_INT) {
    return 0;
  }
  const MtlcType *t = code_generator_binary_get_operand_type_in_context(g, ctx, op);
  if (!t || code_generator_type_is_aggregate(t) ||
      code_generator_binary_resolved_type_float_bits(t) != 0) {
    return 8;
  }
  int s = code_generator_binary_resolved_type_scalar_size(t);
  return (s == 1 || s == 2 || s == 4) ? s : 8;
}

static int mir_int_compare_width(CodeGenerator *g, BinaryFunctionContext *ctx,
                                 const char *op, const IROperand *lhs,
                                 const IROperand *rhs) {
  (void)op;
  int wl = mir_cmp_operand_width(g, ctx, lhs);
  int wr = mir_cmp_operand_width(g, ctx, rhs);
  int m = wl > wr ? wl : wr;
  return m == 4 ? 4 : 8;
}

static int mir_type_is_gp_scalar(CodeGenerator *g, const char *type_name) {
  const MtlcType *t = code_generator_binary_get_resolved_type(g, type_name, 0);
  if (!t) {
    return 0;
  }
  if (code_generator_binary_resolved_type_float_bits(t) != 0) {
    return 0;
  }
  if (code_generator_type_is_aggregate(t)) {
    return 0;
  }
  int sz = code_generator_binary_resolved_type_scalar_size(t);
  return sz == 1 || sz == 2 || sz == 4 || sz == 8;
}

static int mir_type_is_numeric_scalar(CodeGenerator *g, const char *type_name) {
  if (mir_type_is_gp_scalar(g, type_name)) {
    return 1;
  }
  const MtlcType *t = code_generator_binary_get_resolved_type(g, type_name, 0);
  return t && code_generator_binary_resolved_type_float_bits(t) != 0;
}

static int mir_type_is_direct_small_aggregate(CodeGenerator *g,
                                              const char *type_name) {
  const MtlcType *t = code_generator_binary_get_resolved_type(g, type_name, 0);
  if (!t || !code_generator_type_is_aggregate(t)) {
    return 0;
  }
  if (code_generator_binary_resolved_type_float_bits(t) != 0) {
    return 0;
  }
  if (code_generator_abi_classify(t) != ABI_PASS_DIRECT) {
    return 0;
  }
  size_t sz = code_generator_abi_type_size(t);
  return sz == 1 || sz == 2 || sz == 4 || sz == 8;
}

static int mir_type_is_mir_value(CodeGenerator *g, const char *type_name) {
  return mir_type_is_numeric_scalar(g, type_name) ||
         mir_type_is_direct_small_aggregate(g, type_name);
}

static int mir_type_is_indirect_aggregate(CodeGenerator *g,
                                          const char *type_name) {
  const MtlcType *t = code_generator_binary_get_resolved_type(g, type_name, 0);
  return t && code_generator_type_is_aggregate(t) &&
         code_generator_abi_classify(t) == ABI_PASS_INDIRECT;
}

static int mir_type_is_param_value(CodeGenerator *g, const char *type_name) {
  return mir_type_is_mir_value(g, type_name) ||
         mir_type_is_indirect_aggregate(g, type_name);
}

static const MtlcType *mir_local_or_param_type(CodeGenerator *g,
                                     const IRFunction *ir_function,
                                     const char *name, int *is_param_out) {
  if (is_param_out) {
    *is_param_out = 0;
  }
  if (!g || !ir_function || !name) {
    return NULL;
  }
  for (size_t i = 0; i < ir_function->parameter_count; i++) {
    if (ir_function->parameter_names && ir_function->parameter_names[i] &&
        ir_function->parameter_names[i][0] == name[0] &&
        strcmp(ir_function->parameter_names[i], name) == 0) {
      if (is_param_out) {
        *is_param_out = 1;
      }
      return code_generator_binary_get_resolved_type(
          g, ir_function->parameter_types ? ir_function->parameter_types[i]
                                          : NULL,
          0);
    }
  }
  {
    const IRInstruction *declaration =
        ir_function_find_declaration_frozen(ir_function, name);

    if (declaration) {
      return code_generator_binary_get_resolved_type(g, declaration->text, 0);
    }
  }
  return NULL;
}

static int mir_dest_integer_narrow_width(CodeGenerator *g,
                                         BinaryFunctionContext *ctx,
                                         const IROperand *dest,
                                         int *is_signed_out) {
  if (is_signed_out) {
    *is_signed_out = 0;
  }
  if (!g || !ctx || !ctx->function_name || !dest || !dest->name ||
      (dest->kind != IR_OPERAND_SYMBOL && dest->kind != IR_OPERAND_TEMP)) {
    return 0;
  }
  const MtlcType *t = NULL;
  if (dest->kind == IR_OPERAND_TEMP) {
    t = code_generator_binary_get_operand_type_in_context(g, ctx, dest);
  } else {
    IRFunction *irf =
        code_generator_find_ir_function_binary(g, ctx->function_name);
    if (!irf) {
      return 0;
    }
    t = mir_local_or_param_type(g, irf, dest->name, NULL);
    if (!t && g->ir_program) {
      const CgSym *s = code_generator_lookup_symbol(g, dest->name);
      t = s ? s->type : NULL;
    }
  }
  if (!t || code_generator_type_is_aggregate(t) ||
      code_generator_binary_resolved_type_float_bits(t) != 0) {
    return 0;
  }
  int w = code_generator_binary_resolved_type_scalar_size(t);
  if (is_signed_out) {
    *is_signed_out = code_generator_binary_resolved_type_is_signed_integer(t);
  }
  return (w == 1 || w == 2 || w == 4) ? w : 0;
}

static int mir_name_is_indirect_aggregate(CodeGenerator *g,
                                          const IRFunction *ir_function,
                                          const char *name) {
  const MtlcType *t = mir_local_or_param_type(g, ir_function, name, NULL);
  return t && code_generator_type_is_aggregate(t) &&
         code_generator_abi_classify(t) == ABI_PASS_INDIRECT;
}

static int mir_name_is_indirect_struct_local(CodeGenerator *g,
                                             const IRFunction *ir_function,
                                             const char *name) {
  int is_param = 0;
  const MtlcType *t = mir_local_or_param_type(g, ir_function, name, &is_param);
  return t && !is_param && code_generator_type_is_aggregate(t) &&
         code_generator_abi_classify(t) == ABI_PASS_INDIRECT;
}

static int mir_indirect_type_home_bytes(CodeGenerator *g, const MtlcType *t) {
  if (!t || !code_generator_type_is_aggregate(t) ||
      code_generator_abi_classify(t) != ABI_PASS_INDIRECT) {
    return 0;
  }
  (void)g;
  return (int)((code_generator_abi_type_size(t) + 7) & ~(size_t)7);
}

static int mir_name_is_global_aggregate(CodeGenerator *g,
                                        const IRFunction *irf,
                                        const char *name);

static int mir_operand_names_temp(const IROperand *op, const char *name) {
  return op->kind == IR_OPERAND_TEMP && op->name &&
         strcmp(op->name, name) == 0;
}

static int mir_struct_temp_size_from_call(CodeGenerator *g,
                                          const IRInstruction *in,
                                          const char *name) {
  const CgSym *callee = in->text ? code_generator_lookup_symbol(g, in->text)
                                 : NULL;

  if (!callee || callee->kind != CG_SYM_FUNCTION) {
    return 0;
  }
  if (mir_operand_names_temp(&in->dest, name)) {
    const MtlcType *returned = callee->data.function.return_type
                                   ? callee->data.function.return_type
                                   : callee->type;
    int home = mir_indirect_type_home_bytes(g, returned);
    if (home) {
      return home;
    }
  }
  if (!callee->data.function.parameter_types) {
    return 0;
  }
  for (size_t a = 0;
       a < in->argument_count && a < callee->data.function.parameter_count;
       a++) {
    if (mir_operand_names_temp(&in->arguments[a], name)) {
      int home = mir_indirect_type_home_bytes(
          g, callee->data.function.parameter_types[a]);
      if (home) {
        return home;
      }
    }
  }
  return 0;
}

static int mir_struct_temp_size_from_assign(CodeGenerator *g,
                                            const IRFunction *irf,
                                            const IRInstruction *in,
                                            const char *name) {
  const IROperand *other = NULL;
  int home = 0;

  if (mir_operand_names_temp(&in->dest, name)) {
    other = &in->lhs;
  } else if (mir_operand_names_temp(&in->lhs, name)) {
    other = &in->dest;
  }
  if (!other) {
    return 0;
  }
  if (other == &in->lhs && other->kind == IR_OPERAND_STRING) {
    return 16;
  }
  if (other->kind != IR_OPERAND_SYMBOL || !other->name) {
    return 0;
  }
  home = mir_indirect_type_home_bytes(
      g, mir_local_or_param_type(g, irf, other->name, NULL));
  if (home) {
    return home;
  }
  if (mir_name_is_global_aggregate(g, irf, other->name)) {
    const CgSym *global = code_generator_lookup_symbol(g, other->name);
    home = global ? mir_indirect_type_home_bytes(g, global->type) : 0;
  }
  return home;
}

typedef struct {
  const char *name;
  int home;
} MirStructHome;

static MTLC_THREAD_LOCAL struct {
  const IRFunction *irf;
  MirStructHome *slots;
  size_t mask;
} g_mir_struct_homes;

static MirStructHome *mir_struct_home_slot(const char *name) {
  size_t h = mettle_fnv1a_hash(name) & g_mir_struct_homes.mask;
  while (g_mir_struct_homes.slots[h].name &&
         strcmp(g_mir_struct_homes.slots[h].name, name) != 0) {
    h = (h + 1) & g_mir_struct_homes.mask;
  }
  return &g_mir_struct_homes.slots[h];
}

static void mir_struct_home_note(const char *name, int home) {
  MirStructHome *slot = mir_struct_home_slot(name);
  if (!slot->name) {
    slot->name = name;
    slot->home = home;
  } else if (!slot->home) {
    slot->home = home;
  }
}

static void mir_struct_homes_end(void) {
  free(g_mir_struct_homes.slots);
  g_mir_struct_homes.slots = NULL;
  g_mir_struct_homes.irf = NULL;
  g_mir_struct_homes.mask = 0;
}

static void mir_struct_homes_begin(CodeGenerator *g, const IRFunction *irf) {
  size_t names = 0;
  size_t capacity = 16;
  mir_struct_homes_end();
  if (!g || !irf || !g->ir_program) {
    return;
  }
  for (size_t i = 0; i < irf->instruction_count; i++) {
    const IRInstruction *in = &irf->instructions[i];
    if (in->op == IR_OP_CALL) {
      names += 1 + in->argument_count;
    } else if (in->op == IR_OP_ASSIGN) {
      names += 2;
    }
  }
  while (capacity < names * 2) {
    capacity *= 2;
  }
  g_mir_struct_homes.slots =
      (MirStructHome *)calloc(capacity, sizeof(MirStructHome));
  if (!g_mir_struct_homes.slots) {
    return;
  }
  g_mir_struct_homes.mask = capacity - 1;
  for (size_t i = 0; i < irf->instruction_count; i++) {
    const IRInstruction *in = &irf->instructions[i];
    if (in->op == IR_OP_CALL) {
      if (in->dest.kind == IR_OPERAND_TEMP && in->dest.name) {
        mir_struct_home_note(
            in->dest.name,
            mir_struct_temp_size_from_call(g, in, in->dest.name));
      }
      for (size_t a = 0; a < in->argument_count; a++) {
        const IROperand *arg = &in->arguments[a];
        if (arg->kind == IR_OPERAND_TEMP && arg->name) {
          mir_struct_home_note(arg->name,
                               mir_struct_temp_size_from_call(g, in, arg->name));
        }
      }
    } else if (in->op == IR_OP_ASSIGN) {
      if (in->dest.kind == IR_OPERAND_TEMP && in->dest.name) {
        mir_struct_home_note(
            in->dest.name,
            mir_struct_temp_size_from_assign(g, irf, in, in->dest.name));
      }
      if (in->lhs.kind == IR_OPERAND_TEMP && in->lhs.name) {
        mir_struct_home_note(
            in->lhs.name,
            mir_struct_temp_size_from_assign(g, irf, in, in->lhs.name));
      }
    }
  }
  g_mir_struct_homes.irf = irf;
}

static int mir_struct_temp_size(CodeGenerator *g, const IRFunction *irf,
                                const char *name) {
  if (!g || !irf || !name || !g->ir_program) {
    return 0;
  }
  if (g_mir_struct_homes.irf == irf && g_mir_struct_homes.slots) {
    return mir_struct_home_slot(name)->home;
  }
  for (size_t i = 0; i < irf->instruction_count; i++) {
    const IRInstruction *in = &irf->instructions[i];
    int home = 0;

    if (in->op == IR_OP_CALL) {
      home = mir_struct_temp_size_from_call(g, in, name);
    } else if (in->op == IR_OP_ASSIGN) {
      home = mir_struct_temp_size_from_assign(g, irf, in, name);
    }
    if (home) {
      return home;
    }
  }
  return 0;
}

static int mir_operand_struct_home_size(CodeGenerator *g,
                                        const IRFunction *irf,
                                        const IROperand *op) {
  if (op->kind == IR_OPERAND_SYMBOL && op->name) {
    if (!mir_name_is_indirect_struct_local(g, irf, op->name)) {
      return 0;
    }
    const MtlcType *t = mir_local_or_param_type(g, irf, op->name, NULL);
    return mir_indirect_type_home_bytes(g, t);
  }
  if (op->kind == IR_OPERAND_TEMP && op->name) {
    return mir_struct_temp_size(g, irf, op->name);
  }
  return 0;
}

static int mir_name_is_indirect_param(CodeGenerator *g,
                                      const IRFunction *ir_function,
                                      const char *name) {
  int is_param = 0;
  const MtlcType *t = mir_local_or_param_type(g, ir_function, name, &is_param);
  return t && is_param && code_generator_type_is_aggregate(t) &&
         code_generator_abi_classify(t) == ABI_PASS_INDIRECT;
}

static int mir_name_is_global_aggregate(CodeGenerator *g,
                                        const IRFunction *irf,
                                        const char *name) {
  if (!g || !name || mir_local_or_param_type(g, irf, name, NULL)) {
    return 0;
  }
  if (!mir_name_is_global_variable(g, name)) {
    return 0;
  }
  const CgSym *s = code_generator_lookup_symbol(g, name);
  return s && s->type && code_generator_type_is_aggregate(s->type) &&
         !code_generator_binary_symbol_is_scalar_accessible(g, name);
}

static int mir_name_is_string_local(CodeGenerator *g, const IRFunction *irf,
                                    const char *name) {
  int is_param = 0;
  const MtlcType *t = mir_local_or_param_type(g, irf, name, &is_param);
  return t && !is_param && t->kind == MTLC_TYPE_STRING;
}

static const IRInstruction *mir_temp_first_def(const IRFunction *function,
                                               const char *name);

static int mir_temp_is_indirect_call_result(const IRFunction *irf,
                                            const IROperand *op) {
  const IRInstruction *in;
  if (!irf || op->kind != IR_OPERAND_TEMP || !op->name) {
    return 0;
  }
  in = mir_temp_first_def(irf, op->name);
  return in && in->op == IR_OP_CALL_INDIRECT &&
         (in->lhs.kind == IR_OPERAND_TEMP || in->lhs.kind == IR_OPERAND_SYMBOL);
}

static int mir_indirect_source_is_supported(CodeGenerator *g,
                                            const IRFunction *irf,
                                            const IROperand *op) {
  if (op->kind == IR_OPERAND_STRING) {
    return 1;
  }
  if (mir_operand_struct_home_size(g, irf, op) > 0) {
    return 1;
  }
  if (mir_temp_is_indirect_call_result(irf, op)) {
    return 1;
  }
  return op->kind == IR_OPERAND_SYMBOL && op->name &&
         (mir_name_is_indirect_param(g, irf, op->name) ||
          mir_name_is_global_aggregate(g, irf, op->name));
}

typedef struct {
  const IRFunction *function;
  size_t count;
  const char **names;
  size_t *first;
  size_t mask;
} MirTempDefIndex;

static MTLC_THREAD_LOCAL MirTempDefIndex g_mir_temp_defs;

static void mir_temp_defs_end(void) {
  free(g_mir_temp_defs.names);
  free(g_mir_temp_defs.first);
  memset(&g_mir_temp_defs, 0, sizeof(g_mir_temp_defs));
}

static void mir_temp_defs_begin(const IRFunction *function) {
  size_t capacity = 16;
  const char **names = NULL;
  size_t *first = NULL;
  mir_temp_defs_end();
  while (capacity < function->instruction_count * 2 + 2) {
    capacity *= 2;
  }
  names = (const char **)calloc(capacity, sizeof(*names));
  first = (size_t *)malloc(capacity * sizeof(*first));
  if (!names || !first) {
    free(names);
    free(first);
    return;
  }
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *in = &function->instructions[i];
    size_t slot;
    if (in->dest.kind != IR_OPERAND_TEMP || !in->dest.name) {
      continue;
    }
    slot = (size_t)mettle_fnv1a_hash(in->dest.name) & (capacity - 1);
    while (names[slot] && strcmp(names[slot], in->dest.name) != 0) {
      slot = (slot + 1) & (capacity - 1);
    }
    if (!names[slot]) {
      names[slot] = in->dest.name;
      first[slot] = i;
    }
  }
  g_mir_temp_defs.function = function;
  g_mir_temp_defs.count = function->instruction_count;
  g_mir_temp_defs.names = names;
  g_mir_temp_defs.first = first;
  g_mir_temp_defs.mask = capacity - 1;
}

static const IRInstruction *mir_temp_first_def(const IRFunction *function,
                                               const char *name) {
  if (g_mir_temp_defs.function == function &&
      g_mir_temp_defs.count == function->instruction_count) {
    size_t slot = (size_t)mettle_fnv1a_hash(name) & g_mir_temp_defs.mask;
    while (g_mir_temp_defs.names[slot]) {
      if (strcmp(g_mir_temp_defs.names[slot], name) == 0) {
        return &function->instructions[g_mir_temp_defs.first[slot]];
      }
      slot = (slot + 1) & g_mir_temp_defs.mask;
    }
    return NULL;
  }
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *in = &function->instructions[i];
    if (in->dest.kind == IR_OPERAND_TEMP && in->dest.name &&
        strcmp(in->dest.name, name) == 0) {
      return in;
    }
  }
  return NULL;
}

static int mir_temp_is_float(CodeGenerator *g, const IRFunction *function,
                             const char *name, int depth) {
  if (!name || depth > 16) {
    return 0;
  }
  {
    const IRInstruction *in = mir_temp_first_def(function, name);
    if (!in) {
      return 0;
    }
    if (in->is_float) {
      if (in->op == IR_OP_BINARY && in->text && mir_is_comparison(in->text)) {
        return 0;
      }
      if (in->op == IR_OP_CAST && in->text) {
        const MtlcType *target =
            code_generator_binary_get_resolved_type(g, in->text, 0);
        if (target && !code_generator_type_is_aggregate(target) &&
            code_generator_binary_resolved_type_float_bits(target) == 0) {
          return 0;
        }
      }
      return 1;
    }
    if (in->op == IR_OP_ASSIGN && in->lhs.kind == IR_OPERAND_TEMP) {
      return mir_temp_is_float(g, function, in->lhs.name, depth + 1);
    }
    if (in->op == IR_OP_CALL && in->text && g->ir_program) {
      const CgSym *callee = code_generator_lookup_symbol(g, in->text);
      if (callee && callee->kind == CG_SYM_FUNCTION) {
        return code_generator_binary_resolved_type_float_bits(
                   callee->data.function.return_type) != 0;
      }
    }
    if (in->op == IR_OP_CALL_INDIRECT && in->lhs.kind == IR_OPERAND_TEMP) {
      return code_generator_binary_resolved_type_float_bits(in->value_type) !=
             0;
    }
    if (in->op == IR_OP_CALL_INDIRECT && g->ir_program &&
        ir_operand_is_symbol(&in->lhs)) {
      const MtlcType *ft = mir_local_or_param_type(g, function, in->lhs.name, NULL);
      const CgSym *callee = ft ? NULL : code_generator_lookup_symbol(g,
                                                       in->lhs.name);
      if (ft && ft->kind != MTLC_TYPE_FUNCTION_POINTER) {
        ft = NULL;
      }
      if (!ft) {
        ft = (callee && callee->type &&
              callee->type->kind == MTLC_TYPE_FUNCTION_POINTER)
                 ? callee->type
                 : NULL;
      }
      return code_generator_binary_resolved_type_float_bits(
                 ft ? ft->fn_return_type : NULL) != 0;
    }
    return 0;
  }
}

static void mir_call_trace(const char *sub) {
  if (mir_env_trace()) {
    fprintf(stderr, "MIR-CALLBAIL\t%s\n", sub);
  }
}

static void mir_call_trace_named(const char *sub, const char *name) {
  if (mir_env_trace()) {
    fprintf(stderr, "MIR-CALLBAIL\t%s\t%s\n", sub, name ? name : "?");
  }
}

static int mir_call_is_runtime_trap(const IRInstruction *in) {
  return in->text && (strcmp(in->text, "mettle_crash_trap_ex") == 0 ||
                      strcmp(in->text, "mettle_crash_trap") == 0);
}

static int mir_call_is_runtime_hook(const IRInstruction *in);
static int mir_runtime_hook_is_supported(const IRInstruction *in);
static int mir_call_sysv_arg_class(CodeGenerator *g, const IRInstruction *in,
                                   size_t a, BinarySysvAggregate *agg);
static int mir_sysv_arg_is_packed_value(CodeGenerator *g,
                                        const IRInstruction *in, size_t a);
static int mir_untyped_float_bits(CodeGenerator *g, const IRFunction *irf,
                                  const IROperand *op);

static int mir_emit_string_literal_arg(MirFunction *fn, const IROperand *arg,
                                       MtlcType *pt, MirOperand dst);

static int mir_untyped_aggregate_arg_size(CodeGenerator *g,
                                          const IRFunction *irf,
                                          const IROperand *op);

static int mir_asm_next_binding(const char **cursor, char *name,
                                size_t capacity) {
  const char *at = *cursor ? strchr(*cursor, '{') : NULL;
  while (at) {
    const char *start = at + 1;
    const char *end;
    size_t length;
    while (*start == ' ' || *start == '\t') {
      start++;
    }
    end = start;
    while (*end && *end != '}' && *end != ' ' && *end != '\t') {
      end++;
    }
    length = (size_t)(end - start);
    while (*end == ' ' || *end == '\t') {
      end++;
    }
    if (*end == '}' && length > 0 && length < capacity) {
      memcpy(name, start, length);
      name[length] = '\0';
      *cursor = end + 1;
      return 1;
    }
    at = strchr(at + 1, '{');
  }
  *cursor = NULL;
  return 0;
}

static int mir_name_is_volatile_global_scalar(CodeGenerator *g,
                                              const char *name) {
  return mir_name_is_global_variable(g, name) &&
         mir_global_is_volatile(g, name) &&
         code_generator_binary_symbol_is_scalar_accessible(g, name);
}

static const BinaryGpRegister MIR_SYSCALL_SYSV_REGISTERS[] = {
    BINARY_GP_RDI, BINARY_GP_RSI, BINARY_GP_RDX,
    BINARY_GP_R10, BINARY_GP_R8,  BINARY_GP_R9};
static const BinaryGpRegister MIR_SYSCALL_NT_REGISTERS[] = {
    BINARY_GP_R10, BINARY_GP_RDX, BINARY_GP_R8, BINARY_GP_R9};
#define MIR_SYSCALL_NT_STACK_OFFSET 0x28

static int mir_call_is_syscall(const IRInstruction *in) {
  return in->text && strcmp(in->text, IR_SYSCALL_CALL_NAME) == 0;
}

static int mir_syscall_operand_split(const IRInstruction *in,
                                     const BinaryGpRegister **registers_out,
                                     size_t *register_count_out,
                                     size_t *stacked_out) {
  const BinaryAbi *abi = code_generator_binary_active_abi();
  int nt = abi->shadow_space_size > 0;
  size_t register_count =
      nt ? sizeof(MIR_SYSCALL_NT_REGISTERS) / sizeof(*MIR_SYSCALL_NT_REGISTERS)
         : sizeof(MIR_SYSCALL_SYSV_REGISTERS) /
               sizeof(*MIR_SYSCALL_SYSV_REGISTERS);
  size_t arguments = 0;

  if (in->argument_count == 0) {
    return 0;
  }
  arguments = in->argument_count - 1;
  if (arguments > register_count && !nt) {
    return 0;
  }
  *registers_out = nt ? MIR_SYSCALL_NT_REGISTERS : MIR_SYSCALL_SYSV_REGISTERS;
  *register_count_out = register_count;
  *stacked_out = arguments > register_count ? arguments - register_count : 0;
  return 1;
}

static int mir_call_is_inline_zero_fill(const IRInstruction *in) {
  size_t a = 0;

  if (!in->text || strcmp(in->text, "memset") != 0 ||
      in->argument_count != 3 || !in->arguments ||
      in->dest.kind != IR_OPERAND_NONE) {
    return 0;
  }
  for (a = 0; a < 3; a++) {
    if (in->arguments[a].kind != IR_OPERAND_TEMP &&
        in->arguments[a].kind != IR_OPERAND_SYMBOL &&
        in->arguments[a].kind != IR_OPERAND_INT) {
      return 0;
    }
  }
  return 1;
}

static int mir_arg_float_bits(CodeGenerator *g, const IRFunction *ir_function,
                              const IROperand *op);

static int mir_indirect_call_uses_own_types(const MtlcType *ft,
                                            const IRInstruction *in) {
  if (!ft) {
    return 1;
  }
  if (in->argument_count != ft->fn_param_count) {
    return 1;
  }
  for (size_t a = 0; ft->fn_param_types && a < ft->fn_param_count; a++) {
    MtlcType *pt = ft->fn_param_types[a];
    if (pt && (code_generator_type_is_aggregate(pt) ||
               code_generator_binary_type_is_string(pt))) {
      return 1;
    }
  }
  return ft->fn_return_type &&
         (code_generator_type_is_aggregate(ft->fn_return_type) ||
          code_generator_binary_type_is_string(ft->fn_return_type));
}

static const MtlcType *mir_indirect_call_type(CodeGenerator *g,
                                    const IRFunction *ir_function,
                                    const IRInstruction *in) {
  if (!g || !in || in->lhs.kind != IR_OPERAND_SYMBOL || !in->lhs.name) {
    return NULL;
  }
  const MtlcType *local = mir_local_or_param_type(g, ir_function, in->lhs.name, NULL);
  if (local && local->kind == MTLC_TYPE_FUNCTION_POINTER) {
    return local;
  }
  const CgSym *sym = g->ir_program ? code_generator_lookup_symbol(g,
                                                      in->lhs.name)
                                : NULL;
  return (sym && sym->type && sym->type->kind == MTLC_TYPE_FUNCTION_POINTER)
             ? sym->type
             : NULL;
}

static IRFunction *mir_find_ir_function_named(CodeGenerator *g,
                                              const char *name) {
  if (!g || !name || !name[0]) {
    return NULL;
  }
  IRFunction *f = code_generator_find_ir_function_binary(g, name);
  if (!f && name[0] == '@') {
    f = code_generator_find_ir_function_binary(g, name + 1);
  }
  return f;
}

static int mir_float_slot_is_encoder_scratch(const BinaryAbi *abi,
                                             size_t index) {
  return abi && abi->float_param_registers && index < abi->float_param_count &&
         mir_xmm_is_encoder_scratch(abi->float_param_registers[index]);
}

static int mir_arg_kind_is_value(const IROperand *arg, int allow_float,
                                 int allow_string) {
  switch (arg->kind) {
  case IR_OPERAND_TEMP:
  case IR_OPERAND_SYMBOL:
  case IR_OPERAND_INT:
    return 1;
  case IR_OPERAND_FLOAT:
    return allow_float;
  case IR_OPERAND_STRING:
    return allow_string;
  default:
    return 0;
  }
}

static int mir_indirect_dest_kind_supported(const IRInstruction *in) {
  return in->dest.kind == IR_OPERAND_NONE ||
         in->dest.kind == IR_OPERAND_TEMP ||
         in->dest.kind == IR_OPERAND_SYMBOL;
}

static int mir_untyped_indirect_is_supported(CodeGenerator *g,
                                             const IRFunction *ir_function,
                                             const IRInstruction *in) {
  const BinaryAbi *abi = code_generator_binary_active_abi();
  size_t float_slot = 0;

  if (in->lhs.kind == IR_OPERAND_TEMP &&
      mir_temp_is_float(g, (IRFunction *)ir_function, in->lhs.name, 0)) {
    mir_call_trace("indirect_no_type");
    return 0;
  }
  for (size_t a = 0; a < in->argument_count; a++) {
    const IROperand *arg = &in->arguments[a];
    if (!mir_arg_kind_is_value(arg, 1, 0)) {
      mir_call_trace("indirect_untyped_arg_kind");
      return 0;
    }
    if (mir_arg_float_bits(g, ir_function, arg) != 0 ||
        (arg->kind == IR_OPERAND_TEMP &&
         mir_temp_is_float(g, (IRFunction *)ir_function, arg->name, 0))) {
      size_t slot = abi->counts_classes_separately ? float_slot++ : a;
      if (mir_float_slot_is_encoder_scratch(abi, slot)) {
        mir_call_trace("indirect_untyped_arg_float_scratch_register");
        return 0;
      }
      continue;
    }
    if (arg->kind == IR_OPERAND_SYMBOL && arg->name &&
        (mir_name_is_global_aggregate(g, ir_function, arg->name) ||
         mir_name_is_indirect_aggregate(g, ir_function, arg->name)) &&
        !mir_indirect_source_is_supported(g, ir_function, arg)) {
      mir_call_trace("indirect_untyped_arg_aggregate");
      return 0;
    }
  }
  if (!mir_indirect_dest_kind_supported(in)) {
    mir_call_trace("indirect_dest_kind");
    return 0;
  }
  return 1;
}

static int mir_typed_indirect_arg_is_supported(CodeGenerator *g,
                                               const IRFunction *ir_function,
                                               const IROperand *arg,
                                               MtlcType *pt,
                                               const BinaryAbi *abi,
                                               size_t index,
                                               size_t *float_slot) {
  int is_float;

  if (!pt) {
    mir_call_trace("indirect_arg_no_type");
    return 0;
  }
  if (!code_generator_binary_resolved_type_is_abi_supported(pt, 0)) {
    mir_call_trace("indirect_arg_unsupported");
    return 0;
  }
  if (code_generator_type_is_aggregate(pt) ||
      code_generator_binary_type_is_string(pt) ||
      code_generator_abi_classify(pt) == ABI_PASS_INDIRECT) {
    mir_call_trace("indirect_arg_aggregate");
    return 0;
  }
  is_float = code_generator_binary_resolved_type_float_bits(pt) != 0;
  if (is_float) {
    size_t slot =
        abi && abi->counts_classes_separately ? (*float_slot)++ : index;
    if (mir_float_slot_is_encoder_scratch(abi, slot)) {
      mir_call_trace("indirect_arg_float_scratch_register");
      return 0;
    }
  }
  if (!mir_arg_kind_is_value(arg, is_float, !is_float)) {
    mir_call_trace(is_float ? "indirect_arg_float_operand_kind"
                            : "indirect_arg_operand_kind");
    return 0;
  }
  if (arg->kind == IR_OPERAND_SYMBOL && arg->name &&
      mir_name_is_global_aggregate(g, ir_function, arg->name)) {
    mir_call_trace("indirect_arg_aggregate_value");
    return 0;
  }
  if (arg->kind == IR_OPERAND_STRING &&
      !code_generator_binary_type_is_cstring(pt)) {
    mir_call_trace("indirect_arg_string_non_cstring");
    return 0;
  }
  return 1;
}

static int mir_call_indirect_is_supported(CodeGenerator *g,
                                          const IRFunction *ir_function,
                                          const IRInstruction *in) {
  const BinaryAbi *abi = NULL;
  size_t float_slot = 0;
  const MtlcType *ft = NULL;
  MtlcType *ret = NULL;

  if (!in ||
      (in->lhs.kind != IR_OPERAND_SYMBOL && in->lhs.kind != IR_OPERAND_TEMP) ||
      !in->lhs.name) {
    mir_call_trace("indirect_no_symbol");
    return 0;
  }
  if (in->argument_count > MIR_MAX_PARAMS) {
    mir_call_trace("indirect_args>max");
    return 0;
  }
  ft = mir_indirect_call_type(g, ir_function, in);
  if (ft && mir_indirect_call_uses_own_types(ft, in)) {
    ft = NULL;
  }
  if (!ft) {
    return mir_untyped_indirect_is_supported(g, ir_function, in);
  }
  if (in->argument_count != ft->fn_param_count) {
    mir_call_trace("indirect_arity_mismatch");
    return 0;
  }
  ret = ft->fn_return_type;
  if (!code_generator_binary_resolved_type_is_abi_supported(ret, 1)) {
    mir_call_trace("indirect_ret_unsupported");
    return 0;
  }
  if (ret && (code_generator_type_is_aggregate(ret) ||
              code_generator_binary_type_is_string(ret))) {
    mir_call_trace("indirect_ret_aggregate");
    return 0;
  }
  if (!mir_indirect_dest_kind_supported(in)) {
    mir_call_trace("indirect_dest_kind");
    return 0;
  }
  abi = code_generator_binary_active_abi();
  for (size_t a = 0; a < in->argument_count; a++) {
    if (!mir_typed_indirect_arg_is_supported(
            g, ir_function, &in->arguments[a],
            ft->fn_param_types ? ft->fn_param_types[a] : NULL, abi, a,
            &float_slot)) {
      return 0;
    }
  }
  return 1;
}

typedef enum {
  MIR_ADDROF_UNSUPPORTED = 0,
  MIR_ADDROF_LOCAL,
  MIR_ADDROF_GLOBAL,
  MIR_ADDROF_FUNCTION,
  MIR_ADDROF_INDIRECT_PARAM
} MirAddrofKind;

static MirAddrofKind mir_addressof_kind(CodeGenerator *g,
                                        const IRFunction *ir_function,
                                        const IRInstruction *in) {
  if (in->lhs.kind != IR_OPERAND_SYMBOL || !in->lhs.name) {
    return MIR_ADDROF_UNSUPPORTED;
  }
  int is_param = 0;
  const MtlcType *t = mir_local_or_param_type(g, ir_function, in->lhs.name, &is_param);
  if (!t) {
    const CgSym *sym = g && g->ir_program
                      ? code_generator_lookup_symbol(g, in->lhs.name)
                      : NULL;
    if ((sym && sym->kind == CG_SYM_FUNCTION) ||
        mir_find_ir_function_named(g, in->lhs.name)) {
      return MIR_ADDROF_FUNCTION;
    }
    return mir_name_is_global_variable(g, in->lhs.name) ? MIR_ADDROF_GLOBAL
                                                        : MIR_ADDROF_UNSUPPORTED;
  }
  if (is_param && code_generator_type_is_aggregate(t) &&
      code_generator_abi_classify(t) == ABI_PASS_INDIRECT) {
    return MIR_ADDROF_INDIRECT_PARAM;
  }
  return MIR_ADDROF_LOCAL;
}

static int mir_arg_float_bits(CodeGenerator *g, const IRFunction *ir_function,
                              const IROperand *op) {
  if (!op) {
    return 0;
  }
  if (op->kind == IR_OPERAND_FLOAT) {
    return op->float_bits == 32 ? 32 : 64;
  }
  if (op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL) {
    if (op->float_bits == 32 || op->float_bits == 64) {
      return op->float_bits;
    }
    if (op->kind == IR_OPERAND_SYMBOL && op->name) {
      const MtlcType *lt = mir_local_or_param_type(g, ir_function, op->name, NULL);
      if (lt) {
        return code_generator_binary_resolved_type_float_bits(lt);
      }
      if (g && g->ir_program) {
        const CgSym *s = code_generator_lookup_symbol(g, op->name);
        if (s) {
          return code_generator_binary_resolved_type_float_bits(s->type);
        }
      }
    }
  }
  return 0;
}

static int mir_call_sysv_returns_in_gp_registers(CodeGenerator *g,
                                                 const char *callee_name,
                                                 const MtlcType *ret,
                                                 BinarySysvAggregate *out) {
  BinarySysvAggregate agg;
  size_t e = 0;
  if (!out) {
    out = &agg;
  }
  if (!callee_name ||
      !code_generator_binary_active_abi()->counts_classes_separately ||
      !code_generator_binary_function_is_abi_public(g, callee_name)) {
    return 0;
  }
  if (!code_generator_binary_classify_sysv_aggregate(ret, out) ||
      out->in_memory || out->eightbyte_count == 0 ||
      out->eightbyte_count > 2) {
    return 0;
  }
  (void)e;
  return 1;
}

static int mir_sysv_aggregate_class(CodeGenerator *g, const char *fn_name,
                                    const MtlcType *t, BinarySysvAggregate *agg) {
  if (!t || !fn_name ||
      !code_generator_binary_active_abi()->counts_classes_separately ||
      !code_generator_binary_function_is_abi_public(g, fn_name)) {
    return 0;
  }
  return code_generator_binary_classify_sysv_aggregate(t, agg) &&
         (agg->in_memory || agg->eightbyte_count > 0);
}

static const char *mir_operand_kind_name(int kind) {
  switch (kind) {
  case IR_OPERAND_NONE: return "none";
  case IR_OPERAND_TEMP: return "temp";
  case IR_OPERAND_SYMBOL: return "symbol";
  case IR_OPERAND_INT: return "int";
  case IR_OPERAND_FLOAT: return "float";
  case IR_OPERAND_STRING: return "string";
  case IR_OPERAND_LABEL: return "label";
  default: return "?";
  }
}

static int mir_runtime_trap_is_supported(CodeGenerator *g,
                                         const IRInstruction *in) {
  if (!g->generate_stack_trace_support && !g->live) {
    return 1;
  }
  if (strcmp(in->text, "mettle_crash_trap_ex") == 0) {
    for (size_t a = 2; a < in->argument_count && a < 4; a++) {
      int kind = in->arguments[a].kind;
      if (kind != IR_OPERAND_INT && kind != IR_OPERAND_TEMP &&
          kind != IR_OPERAND_SYMBOL) {
        mir_call_trace("trap_detail_kind");
        return 0;
      }
    }
    return 1;
  }
  if (in->argument_count < 1 ||
      in->arguments[0].kind != IR_OPERAND_STRING) {
    mir_call_trace("trap_message_kind");
    return 0;
  }
  return 1;
}

static int mir_syscall_is_supported(const IRInstruction *in) {
  const BinaryGpRegister *registers = NULL;
  size_t register_count = 0;
  size_t stacked = 0;

  if (!mir_syscall_operand_split(in, &registers, &register_count, &stacked)) {
    mir_call_trace("syscall_args>max");
    return 0;
  }
  for (size_t a = 0; a < in->argument_count; a++) {
    if (in->arguments[a].kind == IR_OPERAND_STRING) {
      mir_call_trace("syscall_string_operand");
      return 0;
    }
  }
  return 1;
}

static int mir_unknown_callee_is_supported(CodeGenerator *g,
                                           const IRFunction *ir_function,
                                           const IRInstruction *in) {
  const BinaryAbi *abi = code_generator_binary_active_abi();
  size_t float_slot = 0;

  for (size_t a = 0; a < in->argument_count; a++) {
    const IROperand *arg = &in->arguments[a];
    if (!mir_arg_kind_is_value(arg, 1, 0)) {
      mir_call_trace_named("unknown_arg_kind", in->text);
      return 0;
    }
    if (arg->kind == IR_OPERAND_SYMBOL && arg->name &&
        (mir_name_is_global_aggregate(g, ir_function, arg->name) ||
         mir_name_is_indirect_aggregate(g, ir_function, arg->name))) {
      mir_call_trace_named("unknown_arg_aggregate", in->text);
      return 0;
    }
    if (mir_arg_float_bits(g, ir_function, arg) != 0 ||
        (arg->kind == IR_OPERAND_TEMP &&
         mir_temp_is_float(g, (IRFunction *)ir_function, arg->name, 0))) {
      size_t slot = abi->counts_classes_separately ? float_slot++ : a;
      if (mir_float_slot_is_encoder_scratch(abi, slot)) {
        mir_call_trace_named("unknown_arg_float_scratch_register", in->text);
        return 0;
      }
    }
  }
  if (!mir_indirect_dest_kind_supported(in)) {
    mir_call_trace_named("unknown_dest_kind", in->text);
    return 0;
  }
  if (mir_operand_struct_home_size(g, ir_function, &in->dest) > 0 ||
      (in->value_type &&
       (code_generator_type_is_aggregate(in->value_type) ||
        code_generator_binary_type_is_string(in->value_type)))) {
    mir_call_trace_named("unknown_ret_aggregate", in->text);
    return 0;
  }
  return 1;
}

static int mir_sysv_extern_call_is_supported(CodeGenerator *g,
                                             const IRFunction *ir_function,
                                             const IRInstruction *in,
                                             const MtlcType *ret,
                                             int *returns_in_gp) {
  const BinaryAbi *abi = code_generator_binary_active_abi();

  *returns_in_gp = 0;
  if (!abi->counts_classes_separately ||
      !code_generator_binary_function_is_abi_public(g, in->text)) {
    return 1;
  }
  if (ret && code_generator_type_is_aggregate(ret) &&
      mir_call_sysv_returns_in_gp_registers(g, in->text, (MtlcType *)ret,
                                            NULL)) {
    if (in->dest.kind != IR_OPERAND_TEMP &&
        in->dest.kind != IR_OPERAND_SYMBOL) {
      mir_call_trace("sysv_extern_aggregate_ret");
      return 0;
    }
    *returns_in_gp = 1;
  }
  for (size_t a = 0; a < in->argument_count; a++) {
    BinarySysvAggregate agg;
    if (mir_call_sysv_arg_class(g, in, a, &agg) &&
        !mir_indirect_source_is_supported(g, ir_function, &in->arguments[a]) &&
        !mir_sysv_arg_is_packed_value(g, in, a)) {
      mir_call_trace_named("sysv_extern_aggregate_arg", in->text);
      return 0;
    }
  }
  return 1;
}

static int mir_known_arg_is_supported(CodeGenerator *g,
                                      const IRFunction *ir_function,
                                      const IROperand *arg, MtlcType *pt,
                                      const BinaryAbi *abi, size_t index,
                                      int hidden, size_t *float_slot) {
  if (!pt) {
    mir_call_trace("arg_no_type");
    return 0;
  }
  if (code_generator_binary_resolved_type_float_bits(pt) != 0) {
    size_t slot = abi && abi->counts_classes_separately
                      ? (*float_slot)++
                      : index + (size_t)hidden;
    if (mir_float_slot_is_encoder_scratch(abi, slot)) {
      mir_call_trace("arg_float_scratch_register");
      return 0;
    }
    if (!mir_arg_kind_is_value(arg, 1, 0)) {
      mir_call_trace("arg_float_operand_kind");
      return 0;
    }
    if (arg->kind == IR_OPERAND_SYMBOL && arg->name &&
        mir_name_is_global_aggregate(g, ir_function, arg->name)) {
      mir_call_trace("arg_aggregate_scalar_param");
      return 0;
    }
    return 1;
  }
  if (code_generator_abi_classify(pt) == ABI_PASS_INDIRECT) {
    if (!mir_indirect_source_is_supported(g, ir_function, arg)) {
      mir_call_trace("arg_struct_nonlocal");
      return 0;
    }
    return 1;
  }
  if (!mir_arg_kind_is_value(arg, 1, 1)) {
    mir_call_trace_named("arg_operand_kind",
                         mir_operand_kind_name((int)arg->kind));
    return 0;
  }
  if (arg->kind == IR_OPERAND_SYMBOL && arg->name &&
      mir_name_is_global_aggregate(g, ir_function, arg->name) &&
      !mir_indirect_source_is_supported(g, ir_function, arg)) {
    mir_call_trace("arg_aggregate_scalar_param");
    return 0;
  }
  return 1;
}

static int mir_call_is_supported(CodeGenerator *g,
                                 const IRFunction *ir_function,
                                 const IRInstruction *in) {
  const CgSym *callee = NULL;
  const MtlcType *ret = NULL;
  const BinaryAbi *abi = NULL;
  size_t float_slot = 0;
  int sysv_gp_return = 0;
  int hidden = 0;

  if (!in->text || in->text[0] == '\0') {
    mir_call_trace("no_name");
    return 0;
  }
  if (mir_call_is_runtime_trap(in)) {
    return mir_runtime_trap_is_supported(g, in);
  }
  if (mir_call_is_runtime_hook(in)) {
    return mir_runtime_hook_is_supported(in);
  }
  if (mir_call_is_inline_zero_fill(in)) {
    return 1;
  }
  if (mir_call_is_syscall(in)) {
    return mir_syscall_is_supported(in);
  }
  if (in->argument_count > MIR_MAX_PARAMS) {
    mir_call_trace("args>max");
    return 0;
  }
  callee = g->ir_program ? code_generator_lookup_symbol(g, in->text) : NULL;
  if (!callee || callee->kind != CG_SYM_FUNCTION) {
    return mir_unknown_callee_is_supported(g, ir_function, in);
  }
  ret = callee->data.function.return_type ? callee->data.function.return_type
                                          : callee->type;
  if (!mir_sysv_extern_call_is_supported(g, ir_function, in, ret,
                                         &sysv_gp_return)) {
    return 0;
  }
  if (!sysv_gp_return && ret &&
      code_generator_abi_classify(ret) == ABI_PASS_INDIRECT) {
    if (mir_operand_struct_home_size(g, ir_function, &in->dest) == 0) {
      mir_call_trace("ret_indirect");
      return 0;
    }
    hidden = 1;
  }
  size_t fixed = callee->data.function.parameter_count;
  int c_variadic = callee->data.function.is_c_variadic;
  if (c_variadic ? in->argument_count < fixed : fixed != in->argument_count) {
    mir_call_trace_named("arity_mismatch", in->text);
    return 0;
  }
  abi = code_generator_binary_active_abi();
  for (size_t a = 0; a < in->argument_count; a++) {
    if (a >= fixed) {
      if (!mir_arg_kind_is_value(&in->arguments[a], 1, 1)) {
        mir_call_trace("variadic_arg_operand_kind");
        return 0;
      }
      continue;
    }
    if (!mir_known_arg_is_supported(
            g, ir_function, &in->arguments[a],
            callee->data.function.parameter_types
                ? callee->data.function.parameter_types[a]
                : NULL,
            abi, a, hidden, &float_slot)) {
      return 0;
    }
  }
  if (!mir_indirect_dest_kind_supported(in)) {
    mir_call_trace("dest_kind");
    return 0;
  }
  return 1;
}

int mir_materialize_constant_callees(IRFunction *ir_function) {
  if (!ir_function) {
    return 1;
  }
  for (size_t i = 0; i < ir_function->instruction_count; i++) {
    IRInstruction *in = &ir_function->instructions[i];
    IRInstruction assign = {0};
    char name[64];
    if (in->op != IR_OP_CALL_INDIRECT || in->lhs.kind != IR_OPERAND_INT) {
      continue;
    }
    snprintf(name, sizeof(name), ".callee_%zu", i);
    assign.op = IR_OP_ASSIGN;
    assign.location = in->location;
    assign.dest = ir_operand_temp(name);
    assign.lhs = in->lhs;
    if (!assign.dest.name ||
        !ir_function_insert_instruction(ir_function, i, &assign)) {
      return 0;
    }
    i++;
    in = &ir_function->instructions[i];
    in->lhs = ir_operand_temp(name);
    if (!in->lhs.name) {
      return 0;
    }
  }
  return 1;
}

int mir_route_global_call_results(CodeGenerator *generator,
                                  IRFunction *ir_function) {
  char tag[METTLE_FUNCTION_JOB_TAG_SIZE];
  if (!generator || !ir_function) {
    return 1;
  }
  for (size_t i = 0; i < ir_function->instruction_count; i++) {
    IRInstruction *in = &ir_function->instructions[i];
    IRInstruction declare = {0};
    IRInstruction assign = {0};
    const CgSym *global;
    char local_name[128];
    if ((in->op != IR_OP_CALL && in->op != IR_OP_CALL_INDIRECT) ||
        !ir_operand_is_symbol(&in->dest) ||
        !mir_name_is_global_aggregate(generator, ir_function, in->dest.name)) {
      continue;
    }
    global = code_generator_lookup_symbol(generator, in->dest.name);
    if (!global || !global->type || !global->type->name) {
      continue;
    }

    snprintf(local_name, sizeof(local_name), "__global_ret_%s", mettle_function_job_tag(tag));
    assign.op = IR_OP_ASSIGN;
    assign.location = in->location;
    assign.dest = ir_operand_symbol(in->dest.name);
    assign.lhs = ir_operand_symbol(local_name);
    ir_operand_destroy(&in->dest);
    in->dest = ir_operand_symbol(local_name);
    declare.op = IR_OP_DECLARE_LOCAL;
    declare.location = in->location;
    declare.dest = ir_operand_symbol(local_name);
    declare.text = mettle_strdup(global->type->name);
    if (!ir_function_insert_instruction(ir_function, i + 1, &assign) ||
        !ir_function_insert_instruction(ir_function, i, &declare)) {
      ir_instruction_destroy(&assign);
      ir_instruction_destroy(&declare);
      return 0;
    }
    ir_instruction_destroy(&assign);
    ir_instruction_destroy(&declare);
    i += 2;
  }
  return 1;
}

static int mir_gate_control(CodeGenerator *generator,
                       const IRFunction *ir_function,
                       const IRInstruction *in, size_t i,
                       int *handled) {
  (void)generator;
  (void)i;
  *handled = 1;
  switch (in->op) {
  case IR_OP_NOP:
  case IR_OP_LABEL:
  case IR_OP_JUMP:
    break;
  case IR_OP_DECLARE_LOCAL:
    if (in->text && !mir_type_is_mir_value(generator, in->text) &&
        !mir_type_is_indirect_aggregate(generator, in->text)) {
      return mir_trace_bail(ir_function, "declare_local:nonscalar");
    }
    break;
  case IR_OP_BRANCH_ZERO:
    if (in->lhs.kind != IR_OPERAND_TEMP && in->lhs.kind != IR_OPERAND_SYMBOL &&
        in->lhs.kind != IR_OPERAND_INT) {
      return mir_trace_bail(ir_function, "branch_zero:operand_kind");
    }
    break;
    break;
  case IR_OP_BRANCH_EQ: {
    const IROperand *eq[2] = {&in->lhs, &in->rhs};
    for (int k = 0; k < 2; k++) {
      if (eq[k]->kind != IR_OPERAND_TEMP && eq[k]->kind != IR_OPERAND_SYMBOL &&
          eq[k]->kind != IR_OPERAND_INT) {
        return mir_trace_bail(ir_function, "branch_eq:operand_kind");
      }
      if (eq[k]->kind == IR_OPERAND_TEMP &&
          mir_temp_is_float(generator, ir_function, eq[k]->name, 0)) {
        return mir_trace_bail(ir_function, "branch_eq:float");
      }
    }
    if (in->is_float) {
      return mir_trace_bail(ir_function, "branch_eq:float");
    }
    break;
  }
  case IR_OP_INLINE_ASM: {
    const char *cursor = in->text;
    char name[128];
    int count = 0;
    while (mir_asm_next_binding(&cursor, name, sizeof(name))) {
      if (mir_local_or_param_type(generator, ir_function, name, NULL)) {
        if (++count > MIR_ASM_MAX_BINDS) {
          return mir_trace_bail(ir_function, "asm:bindings>max");
        }
        continue;
      }
      if (!mir_name_is_global_variable(generator, name)) {
        return mir_trace_bail(ir_function, "asm:binding");
      }
    }
    break;
  }
  default:
    *handled = 0;
    break;
  }
  return 1;
}

static int mir_gate_arith(CodeGenerator *generator,
                       const IRFunction *ir_function,
                       const IRInstruction *in, size_t i,
                       int *handled) {
  (void)generator;
  (void)i;
  *handled = 1;
  switch (in->op) {
  case IR_OP_BINARY: {
    MirOpcode tmp;
    if (!in->text) {
      return mir_trace_bail(ir_function, "binary:no_text");
    }
    if (in->value_type && in->value_type->kind == MTLC_TYPE_STRING) {
      return mir_trace_bail(ir_function, "binary:string");
    }
    if (in->is_float) {
      int sw;
      unsigned char fcc;
      if (!mir_float_arith_opcode(in->text, &tmp) &&
          !mir_float_cmp_info(in->text, 0, &sw, &fcc)) {
        return mir_trace_bail(ir_function, "binary:float_op");
      }
    } else if (!mir_arith_opcode(in->text, &tmp) &&
               !mir_is_comparison(in->text) &&
               strcmp(in->text, "/") != 0 && strcmp(in->text, "%") != 0) {
      return mir_trace_bail(ir_function, "binary:other");
    }
    if (in->dest.kind != IR_OPERAND_TEMP && in->dest.kind != IR_OPERAND_SYMBOL) {
      return mir_trace_bail(ir_function, "binary:dest");
    }
    for (int k = 0; k < 2; k++) {
      const IROperand *o = k == 0 ? &in->lhs : &in->rhs;
      if (o->kind != IR_OPERAND_TEMP && o->kind != IR_OPERAND_SYMBOL &&
          o->kind != IR_OPERAND_INT && o->kind != IR_OPERAND_FLOAT) {
        return mir_trace_bail(ir_function, "binary:operand_kind");
      }
    }
    break;
  }
  default:
    *handled = 0;
    break;
  }
  return 1;
}

static int mir_fma_operand_kind_ok(const IROperand *operand) {
  return operand->kind == IR_OPERAND_TEMP ||
         operand->kind == IR_OPERAND_SYMBOL ||
         operand->kind == IR_OPERAND_INT || operand->kind == IR_OPERAND_FLOAT;
}

static int mir_gate_convert(CodeGenerator *generator,
                       const IRFunction *ir_function,
                       const IRInstruction *in, size_t i,
                       int *handled) {
  (void)generator;
  (void)i;
  *handled = 1;
  switch (in->op) {
  case IR_OP_CAST:
    if (in->dest.kind != IR_OPERAND_TEMP && in->dest.kind != IR_OPERAND_SYMBOL) {
      return mir_trace_bail(ir_function, "cast:dest");
    }
    if (in->lhs.kind != IR_OPERAND_TEMP && in->lhs.kind != IR_OPERAND_SYMBOL &&
        in->lhs.kind != IR_OPERAND_INT && in->lhs.kind != IR_OPERAND_FLOAT) {
      return mir_trace_bail(ir_function, "cast:operand_kind");
    }
    break;
  case IR_OP_UNARY:
    if (!in->text) {
      return mir_trace_bail(ir_function, "unary:float_or_unsupported");
    }
    if (in->is_float) {
      if (strcmp(in->text, "-") != 0 && strcmp(in->text, "+") != 0 &&
          strcmp(in->text, "sqrt") != 0 && strcmp(in->text, "bitsf") != 0 &&
          strcmp(in->text, "fma") != 0) {
        return mir_trace_bail(ir_function, "unary:float_or_unsupported");
      }
      if (strcmp(in->text, "fma") == 0 &&
          (in->argument_count != 1 || !mir_fma_operand_kind_ok(&in->rhs) ||
           !mir_fma_operand_kind_ok(&in->arguments[0]))) {
        return mir_trace_bail(ir_function, "unary:operand_kind");
      }
    } else if (strcmp(in->text, "-") != 0 && strcmp(in->text, "~") != 0 &&
               strcmp(in->text, "+") != 0 && strcmp(in->text, "!") != 0 &&
               strcmp(in->text, "popcnt") != 0 &&
               strcmp(in->text, "popcnt64") != 0 &&
               strcmp(in->text, "f32bits") != 0 &&
               strcmp(in->text, "f64bits") != 0) {
      return mir_trace_bail(ir_function, "unary:float_or_unsupported");
    }
    if (in->dest.kind != IR_OPERAND_TEMP && in->dest.kind != IR_OPERAND_SYMBOL) {
      return 0;
    }
    if (in->lhs.kind != IR_OPERAND_TEMP && in->lhs.kind != IR_OPERAND_SYMBOL &&
        in->lhs.kind != IR_OPERAND_INT && in->lhs.kind != IR_OPERAND_FLOAT) {
      return mir_trace_bail(ir_function, "unary:operand_kind");
    }
    break;
  default:
    *handled = 0;
    break;
  }
  return 1;
}

static int mir_gate_value(CodeGenerator *generator,
                       const IRFunction *ir_function,
                       const IRInstruction *in, size_t i,
                       int *handled) {
  (void)generator;
  (void)i;
  *handled = 1;
  switch (in->op) {
  case IR_OP_ASSIGN:
    if (in->dest.kind != IR_OPERAND_TEMP && in->dest.kind != IR_OPERAND_SYMBOL) {
      return mir_trace_bail(ir_function, "assign:dest");
    }
    if (in->lhs.kind != IR_OPERAND_TEMP && in->lhs.kind != IR_OPERAND_SYMBOL &&
        in->lhs.kind != IR_OPERAND_INT && in->lhs.kind != IR_OPERAND_FLOAT) {
      if (in->lhs.kind == IR_OPERAND_STRING &&
          mir_operand_struct_home_size(generator, ir_function, &in->dest) >
              0) {
        break;
      }
      if (in->lhs.kind == IR_OPERAND_STRING &&
          mir_operand_is_cstring_home(generator, ir_function, &in->dest)) {
        break;
      }
      if (in->lhs.kind == IR_OPERAND_STRING &&
          ir_operand_is_symbol(&in->dest) &&
          mir_name_is_global_aggregate(generator, ir_function,
                                       in->dest.name)) {
        break;
      }
      return mir_trace_bail(ir_function, mir_bail_kind("assign:operand_kind", in->lhs.kind));
    }
    break;
  default:
    *handled = 0;
    break;
  }
  return 1;
}

static int mir_gate_memory(CodeGenerator *generator,
                       const IRFunction *ir_function,
                       const IRInstruction *in, size_t i,
                       int *handled) {
  (void)generator;
  (void)i;
  *handled = 1;
  switch (in->op) {
  case IR_OP_LOAD:
    if (in->lhs.kind == IR_OPERAND_STRING) {
      if (in->is_float || in->rhs.kind != IR_OPERAND_INT ||
          in->rhs.int_value != 8) {
        return mir_trace_bail(ir_function, "load:string_shape");
      }
      if (in->dest.kind != IR_OPERAND_TEMP &&
          in->dest.kind != IR_OPERAND_SYMBOL) {
        return mir_trace_bail(ir_function, "load:dest");
      }
      break;
    }
    if (in->lhs.kind != IR_OPERAND_TEMP && in->lhs.kind != IR_OPERAND_SYMBOL &&
        in->lhs.kind != IR_OPERAND_INT) {
      return mir_trace_bail(ir_function, mir_bail_kind("load:address_kind", in->lhs.kind));
    }
    if (in->dest.kind != IR_OPERAND_TEMP && in->dest.kind != IR_OPERAND_SYMBOL) {
      return mir_trace_bail(ir_function, "load:dest");
    }
    break;
  case IR_OP_STORE:
    if (in->dest.kind != IR_OPERAND_TEMP && in->dest.kind != IR_OPERAND_SYMBOL &&
        in->dest.kind != IR_OPERAND_INT) {
      return mir_trace_bail(ir_function, mir_bail_kind("store:address_kind", in->dest.kind));
    }
    if (in->lhs.kind != IR_OPERAND_TEMP && in->lhs.kind != IR_OPERAND_SYMBOL &&
        in->lhs.kind != IR_OPERAND_INT && in->lhs.kind != IR_OPERAND_FLOAT) {
      return mir_trace_bail(ir_function, "store:value_kind");
    }
    break;
  case IR_OP_PREFETCH:
    if (in->lhs.kind != IR_OPERAND_TEMP && in->lhs.kind != IR_OPERAND_SYMBOL) {
      return mir_trace_bail(ir_function, "prefetch:addr");
    }
    break;
  case IR_OP_ROTATE_ADD:
    if (in->dest.kind != IR_OPERAND_SYMBOL ||
        in->lhs.kind != IR_OPERAND_SYMBOL ||
        in->rhs.kind != IR_OPERAND_SYMBOL || in->is_float ||
        !mir_local_or_param_type(generator, ir_function, in->lhs.name,
                                 NULL) ||
        !mir_local_or_param_type(generator, ir_function, in->rhs.name,
                                 NULL)) {
      return mir_trace_bail(ir_function, "rotate_add:operand");
    }
    break;
  case IR_OP_NEW:
    if (in->dest.kind != IR_OPERAND_TEMP && in->dest.kind != IR_OPERAND_SYMBOL) {
      return mir_trace_bail(ir_function, "new:dest");
    }
    if (in->rhs.kind != IR_OPERAND_NONE && in->rhs.kind != IR_OPERAND_INT &&
        in->rhs.kind != IR_OPERAND_TEMP && in->rhs.kind != IR_OPERAND_SYMBOL) {
      return mir_trace_bail(ir_function, "new:size");
    }
    break;
  default:
    *handled = 0;
    break;
  }
  return 1;
}

static int mir_gate_select(CodeGenerator *generator,
                       const IRFunction *ir_function,
                       const IRInstruction *in, size_t i,
                       int *handled) {
  (void)generator;
  (void)i;
  *handled = 1;
  switch (in->op) {
  case IR_OP_SELECT: {
    const IROperand *sops[3] = {&in->lhs, &in->rhs,
                                in->argument_count > 0 ? &in->arguments[0]
                                                       : NULL};
    if (!sops[2]) {
      return mir_trace_bail(ir_function, "select:no_else");
    }
    for (int s = 0; s < 3; s++) {
      if (sops[s]->kind != IR_OPERAND_TEMP &&
          sops[s]->kind != IR_OPERAND_SYMBOL &&
          sops[s]->kind != IR_OPERAND_INT) {
        return mir_trace_bail(ir_function, "select:operand_kind");
      }
    }
    if (in->dest.kind != IR_OPERAND_TEMP && in->dest.kind != IR_OPERAND_SYMBOL) {
      return mir_trace_bail(ir_function, "select:dest_kind");
    }
    break;
  }
  case IR_OP_RETURN:
    if (in->lhs.kind == IR_OPERAND_STRING) {
      int literal_ok =
          (mir_type_is_indirect_aggregate(generator,
                                          ir_function->return_type_name) &&
           mir_indirect_source_is_supported(generator, ir_function,
                                            &in->lhs)) ||
          code_generator_binary_type_is_cstring(
              code_generator_binary_get_resolved_type(
                  generator, ir_function->return_type_name, 1));
      if (!literal_ok) {
        return mir_trace_bail(ir_function, "return:string_literal");
      }
      break;
    }
    if (in->lhs.kind != IR_OPERAND_NONE && in->lhs.kind != IR_OPERAND_TEMP &&
        in->lhs.kind != IR_OPERAND_SYMBOL && in->lhs.kind != IR_OPERAND_INT &&
        in->lhs.kind != IR_OPERAND_FLOAT) {
      return mir_trace_bail(ir_function, "return:operand_kind");
    }
    if (in->lhs.kind != IR_OPERAND_NONE &&
        mir_type_is_indirect_aggregate(generator,
                                       ir_function->return_type_name) &&
        !mir_indirect_source_is_supported(generator, ir_function, &in->lhs)) {
      return mir_trace_bail(ir_function, "return:indirect_nonlocal");
    }
    break;
  case IR_OP_CALL:
    if (!mir_call_is_supported(generator, ir_function, in)) {
      return mir_trace_bail(ir_function, "call_unsupported");
    }
    break;
  case IR_OP_CALL_INDIRECT:
    if (!mir_call_indirect_is_supported(generator, ir_function, in)) {
      return mir_trace_bail(ir_function, "call_indirect_unsupported");
    }
    break;
  case IR_OP_ADDRESS_OF:
    if (mir_addressof_kind(generator, ir_function, in) ==
        MIR_ADDROF_UNSUPPORTED) {
      mir_call_trace_named("addressof", in->lhs.name);
      return mir_trace_bail(ir_function, "addressof:unsupported");
    }
    if (in->dest.kind != IR_OPERAND_TEMP && in->dest.kind != IR_OPERAND_SYMBOL) {
      return mir_trace_bail(ir_function, "addressof:dest");
    }
    break;
  default:
    *handled = 0;
    break;
  }
  return 1;
}

static int mir_gate_mac(CodeGenerator *generator,
                       const IRFunction *ir_function,
                       const IRInstruction *in, size_t i,
                       int *handled) {
  (void)generator;
  (void)i;
  *handled = 1;
  switch (in->op) {
  case IR_OP_SIMD_SLP_MAC_I8:
  case IR_OP_SIMD_SLP_MAC_I32: {
    if (in->argument_count < 6 || !in->arguments ||
        in->arguments[0].kind != IR_OPERAND_INT ||
        (in->arguments[0].int_value != 4 &&
         in->arguments[0].int_value != 8)) {
      return mir_trace_bail(ir_function, "slp_mac:nonconst_K");
    }
    const IROperand *bases[3] = {&in->dest, &in->lhs, &in->rhs};
    for (int k = 0; k < 3; k++) {
      if (bases[k]->kind != IR_OPERAND_TEMP &&
          bases[k]->kind != IR_OPERAND_SYMBOL) {
        return mir_trace_bail(ir_function, "slp_mac:base_kind");
      }
    }
    const int run_args[5] = {1, 2, 3, 4, 5};
    for (int k = 0; k < 5; k++) {
      const IROperand *o = &in->arguments[run_args[k]];
      if (o->kind != IR_OPERAND_TEMP && o->kind != IR_OPERAND_SYMBOL &&
          o->kind != IR_OPERAND_INT) {
        return mir_trace_bail(ir_function, "slp_mac:arg_kind");
      }
    }
    break;
  }
  default:
    *handled = 0;
    break;
  }
  return 1;
}

static int mir_gate_fill_counter(const IRFunction *ir_function,
                                 const IRInstruction *in,
                                 long long fill_mode) {
  if (fill_mode == 0) {
    int start_zero = (in->arguments[3].kind == IR_OPERAND_INT &&
                      in->arguments[3].int_value == 0);
    int offset_zero = (in->arguments[4].kind == IR_OPERAND_INT &&
                       in->arguments[4].int_value == 0);
    if (!start_zero) {
      if (in->arguments[3].kind != IR_OPERAND_TEMP &&
          in->arguments[3].kind != IR_OPERAND_SYMBOL &&
          in->arguments[3].kind != IR_OPERAND_INT) {
        return mir_trace_bail(ir_function, "simd_fill:start");
      }
    }
    if (!offset_zero) {
      if (in->arguments[4].kind != IR_OPERAND_TEMP &&
          in->arguments[4].kind != IR_OPERAND_SYMBOL &&
          in->arguments[4].kind != IR_OPERAND_INT) {
        return mir_trace_bail(ir_function, "simd_fill:offset_kind");
      }
    }
  }
  return 1;
}

static int mir_gate_fill_value(CodeGenerator *generator,
                               const IRFunction *ir_function,
                               const IRInstruction *in) {
  (void)generator;
  if (in->arguments[2].kind != IR_OPERAND_INT &&
      in->arguments[2].kind != IR_OPERAND_FLOAT &&
      in->arguments[2].kind != IR_OPERAND_TEMP &&
      in->arguments[2].kind != IR_OPERAND_SYMBOL) {
    return mir_trace_bail(ir_function,
                          mir_bail_kind("simd_fill:value",
                                        in->arguments[2].kind));
  }
  return 1;
}

static int mir_gate_fill(CodeGenerator *generator,
                       const IRFunction *ir_function,
                       const IRInstruction *in, size_t i,
                       int *handled) {
  (void)generator;
  (void)i;
  *handled = 1;
  switch (in->op) {
  case IR_OP_SIMD_FILL: {
    if (in->argument_count < 5 ||
        in->arguments[0].kind != IR_OPERAND_INT ||
        (in->arguments[0].int_value != 1 && in->arguments[0].int_value != 2 &&
         in->arguments[0].int_value != 4 &&
         in->arguments[0].int_value != 8) ||
        in->arguments[1].kind != IR_OPERAND_INT) {
      return mir_trace_bail(ir_function, "simd_fill:shape");
    }
    long long fill_mode = in->arguments[1].int_value;
    if (fill_mode != 0 && fill_mode != 1 && fill_mode != 2) {
      return mir_trace_bail(ir_function, "simd_fill:mode");
    }
    if (fill_mode == 2 && in->arguments[3].kind != IR_OPERAND_TEMP &&
        in->arguments[3].kind != IR_OPERAND_SYMBOL &&
        in->arguments[3].kind != IR_OPERAND_INT) {
      return mir_trace_bail(ir_function, "simd_fill:start");
    }
    if (!mir_gate_fill_counter(ir_function, in, fill_mode)) {
      return 0;
    }
    if (in->dest.kind == IR_OPERAND_SYMBOL) {
      if ((fill_mode != 0 && fill_mode != 2) ||
          !mir_local_or_param_type(generator, ir_function, in->dest.name,
                                   NULL)) {
        return mir_trace_bail(ir_function, "simd_fill:writeback");
      }
    }
    if (in->lhs.kind != IR_OPERAND_TEMP && in->lhs.kind != IR_OPERAND_SYMBOL) {
      return mir_trace_bail(ir_function, "simd_fill:base");
    }
    if (in->rhs.kind != IR_OPERAND_TEMP && in->rhs.kind != IR_OPERAND_SYMBOL &&
        in->rhs.kind != IR_OPERAND_INT) {
      return mir_trace_bail(ir_function, "simd_fill:count");
    }
    if (!mir_gate_fill_value(generator, ir_function, in)) {
      return 0;
    }
    break;
  }
  default:
    *handled = 0;
    break;
  }
  return 1;
}

static int mir_gate_affine(CodeGenerator *generator,
                       const IRFunction *ir_function,
                       const IRInstruction *in, size_t i,
                       int *handled) {
  (void)generator;
  (void)i;
  *handled = 1;
  switch (in->op) {
  case IR_OP_SIMD_AFFINE_MAP_F64:
  case IR_OP_SIMD_AFFINE_MAP_F32: {
    if (in->argument_count < 4 || !in->arguments) {
      return mir_trace_bail(ir_function, "affine_map:shape");
    }
    if ((in->lhs.kind != IR_OPERAND_TEMP && in->lhs.kind != IR_OPERAND_SYMBOL) ||
        (in->rhs.kind != IR_OPERAND_TEMP && in->rhs.kind != IR_OPERAND_SYMBOL)) {
      return mir_trace_bail(ir_function, "affine_map:ptr");
    }
    if (in->arguments[0].kind != IR_OPERAND_TEMP &&
        in->arguments[0].kind != IR_OPERAND_SYMBOL &&
        in->arguments[0].kind != IR_OPERAND_INT) {
      return mir_trace_bail(ir_function, "affine_map:count");
    }
    for (int k = 1; k <= 3; k++) {
      if (in->arguments[k].kind == IR_OPERAND_FLOAT) continue;
      if (k == 1 && (in->arguments[k].kind == IR_OPERAND_TEMP ||
                     in->arguments[k].kind == IR_OPERAND_SYMBOL)) {
        continue;
      }
      if (in->arguments[k].kind == IR_OPERAND_TEMP ||
          in->arguments[k].kind == IR_OPERAND_SYMBOL) {
        *handled = 0;
        return 1;
      }
      return mir_trace_bail(ir_function, "affine_map:coeff");
    }
    break;
  }
  default:
    *handled = 0;
    break;
  }
  return 1;
}

static int mir_gate_vloop(CodeGenerator *generator,
                       const IRFunction *ir_function,
                       const IRInstruction *in, size_t i,
                       int *handled) {
  (void)generator;
  (void)i;
  *handled = 1;
  switch (in->op) {
  case IR_OP_SIMD_VLOOP_I32:
  case IR_OP_SIMD_VLOOP_F64: {
    const char *vnames[4];
    const IROperand *vsrcs[4];
    const int vi32 = (in->op == IR_OP_SIMD_VLOOP_I32);
    int vn = 0;
    if (in->argument_count < 7 || !in->arguments) {
      return mir_trace_bail(ir_function, "vloop:shape");
    }
    if (vi32 ? (in->float_bits != 32 && in->float_bits != 8)
             : (in->float_bits != 64 && in->float_bits != 32)) {
      return mir_trace_bail(ir_function, "vloop:width");
    }
    {
      const int vreduce = in->arguments[0].int_value != 0;
      int bridge = vreduce || in->arguments[5].int_value != 0;
      if (!vreduce) {
        if (code_generator_vloop_collect_dist(in, 0, vnames, vsrcs, &vn) <
            0) {
          return mir_trace_bail(ir_function, "vloop:bases");
        }
        if (vn > 3) {
          bridge = 1;
        }
      }
      if (bridge) {
        int slots = mir_kernel_slot_estimate(in);
        if (slots < 0 || slots > MIR_KERNEL_MAX_SLOTS) {
          return mir_trace_bail(ir_function,
                                vreduce ? "vloop:reduce" : "vloop:scalars");
        }
        break;
      }
    }
    for (int vk = 0; vk < vn; vk++) {
      if (!vsrcs[vk] || (vsrcs[vk]->kind != IR_OPERAND_TEMP &&
                         vsrcs[vk]->kind != IR_OPERAND_SYMBOL)) {
        return mir_trace_bail(ir_function, "vloop:ptr");
      }
    }
    if (in->lhs.kind != IR_OPERAND_TEMP && in->lhs.kind != IR_OPERAND_SYMBOL &&
        in->lhs.kind != IR_OPERAND_INT) {
      return mir_trace_bail(ir_function, "vloop:count");
    }
    break;
  }
  default:
    *handled = 0;
    break;
  }
  return 1;
}

static int mir_gate_silu(CodeGenerator *generator,
                       const IRFunction *ir_function,
                       const IRInstruction *in, size_t i,
                       int *handled) {
  (void)generator;
  (void)i;
  *handled = 1;
  switch (in->op) {
  case IR_OP_SIMD_SILU_F32: {
    if (in->argument_count < 1 || !in->arguments ||
        (in->lhs.kind != IR_OPERAND_TEMP &&
         in->lhs.kind != IR_OPERAND_SYMBOL)) {
      return mir_trace_bail(ir_function, "silu:g");
    }
    if (in->arguments[0].kind != IR_OPERAND_TEMP &&
        in->arguments[0].kind != IR_OPERAND_SYMBOL &&
        in->arguments[0].kind != IR_OPERAND_INT) {
      return mir_trace_bail(ir_function, "silu:count");
    }
    if (in->rhs.kind != IR_OPERAND_NONE && in->rhs.kind != IR_OPERAND_STRING &&
        in->rhs.kind != IR_OPERAND_TEMP && in->rhs.kind != IR_OPERAND_SYMBOL) {
      return mir_trace_bail(ir_function, "silu:u");
    }
    break;
  }
  default:
    *handled = 0;
    break;
  }
  return 1;
}

static int mir_gate_inline_kernel(const IRFunction *ir_function,
                                  const IRInstruction *in) {
  if (mir_ir_kernel_for_op(in->op)) {
    int slots = mir_kernel_slot_estimate(in);
    if (slots < 0) {
      return mir_trace_bail(ir_function, "kernel:operand_kind");
    }
    if (slots > MIR_KERNEL_MAX_SLOTS) {
      return mir_trace_bail(ir_function, "kernel:slots");
    }
    return 1;
  }
  char buf[40];
  snprintf(buf, sizeof(buf), "op:%d", (int)in->op);
  return mir_trace_bail(ir_function, buf);
}

static int mir_sysv_bind_param(CodeGenerator *g, const char *fn_name,
                               const MtlcType *pt, MirParam *p) {
  BinarySysvAggregate agg;
  p->sysv_eightbytes = 0;
  p->sysv_in_memory = 0;
  p->sysv_sse[0] = 0;
  p->sysv_sse[1] = 0;
  p->sysv_size = 0;
  p->sysv_direct_sse = 0;
  p->sysv_storage = MIR_VREG_NONE;
  if (!pt || !code_generator_type_is_aggregate(pt) ||
      !mir_sysv_aggregate_class(g, fn_name, pt, &agg)) {
    return 0;
  }
  p->sysv_size = (int)agg.size;
  if (code_generator_abi_classify(pt) != ABI_PASS_INDIRECT) {
    p->sysv_direct_sse =
        agg.eightbyte_count == 1 && agg.classes[0] == BINARY_EIGHTBYTE_SSE;
    return 1;
  }
  if (agg.in_memory) {
    p->sysv_in_memory = 1;
    return 1;
  }
  p->sysv_eightbytes = (int)agg.eightbyte_count;
  for (size_t e = 0; e < agg.eightbyte_count && e < 2; e++) {
    p->sysv_sse[e] = agg.classes[e] == BINARY_EIGHTBYTE_SSE;
  }
  return 1;
}

static void mir_sysv_demote_unfit_params(MirFunction *fn,
                                         const BinaryAbi *abi) {
  size_t ints = fn->returns_indirect ? 1u : 0u;
  size_t sses = 0;
  if (!abi || !abi->counts_classes_separately) {
    return;
  }
  for (size_t i = 0; i < fn->param_count; i++) {
    MirParam *p = &fn->params[i];
    if (p->sysv_in_memory) {
      continue;
    }
    if (p->sysv_eightbytes > 0) {
      size_t need_int = 0;
      size_t need_sse = 0;
      for (int e = 0; e < p->sysv_eightbytes && e < 2; e++) {
        if (p->sysv_sse[e]) {
          need_sse++;
        } else {
          need_int++;
        }
      }
      if (ints + need_int <= abi->int_param_count &&
          sses + need_sse <= abi->float_param_count) {
        ints += need_int;
        sses += need_sse;
      } else {
        p->sysv_eightbytes = 0;
        p->sysv_in_memory = 1;
      }
      continue;
    }
    if (p->is_float || p->sysv_direct_sse) {
      if (sses < abi->float_param_count) {
        sses++;
      }
    } else if (ints < abi->int_param_count) {
      ints++;
    }
  }
}

static int mir_sysv_returns_in_registers(CodeGenerator *g,
                                         const IRFunction *ir_function,
                                         BinarySysvAggregate *agg) {
  const MtlcType *rt = code_generator_binary_get_resolved_type(
      g, ir_function->return_type_name, 1);
  BinarySysvAggregate local;
  if (!agg) {
    agg = &local;
  }
  return rt && code_generator_type_is_aggregate(rt) &&
         mir_sysv_aggregate_class(g, ir_function->name, rt, agg) &&
         !agg->in_memory && agg->eightbyte_count > 0 &&
         (code_generator_abi_classify(rt) == ABI_PASS_INDIRECT ||
          (agg->eightbyte_count == 1 &&
           agg->classes[0] == BINARY_EIGHTBYTE_SSE));
}

static int mir_gate_signature(CodeGenerator *generator,
                              const IRFunction *ir_function) {
  if (ir_function->parameter_count > MIR_MAX_PARAMS) {
    return mir_trace_bail(ir_function, "sig:params>max");
  }
  {
    int pis_float[MIR_MAX_PARAMS];
    for (size_t i = 0; i < ir_function->parameter_count; i++) {
      const char *pt = ir_function->parameter_types
                           ? ir_function->parameter_types[i]
                           : NULL;
      if (!mir_type_is_param_value(generator, pt)) {
        return mir_trace_bail(ir_function, "sig:param_nonscalar");
      }
      const MtlcType *rt = code_generator_binary_get_resolved_type(generator, pt, 0);
      pis_float[i] =
          (rt && code_generator_binary_resolved_type_float_bits(rt) != 0) ? 1 : 0;
    }
    int hidden = mir_type_is_indirect_aggregate(generator,
                                                ir_function->return_type_name) &&
                         !mir_sysv_returns_in_registers(generator, ir_function,
                                                        NULL)
                     ? 1
                     : 0;
    if (ir_function->parameter_count > 0) {
      const BinaryAbi *abi = code_generator_binary_active_abi();
      MirFunction probe;
      BinaryArgLocation locs[MIR_PARAM_SLOTS];
      size_t first_slot[MIR_MAX_PARAMS];
      size_t n = 0;
      memset(&probe, 0, sizeof(probe));
      probe.returns_indirect = hidden;
      for (size_t i = 0; i < ir_function->parameter_count; i++) {
        MirParam *p = &probe.params[probe.param_count++];
        const MtlcType *rt = code_generator_binary_get_resolved_type(
            generator,
            ir_function->parameter_types ? ir_function->parameter_types[i]
                                         : NULL,
            0);
        p->vreg = MIR_VREG_NONE;
        p->arg_index = (int)i;
        p->width = 8;
        p->is_signed = 0;
        p->is_float = pis_float[i];
        mir_sysv_bind_param(generator, ir_function->name, rt, p);
      }
      mir_sysv_demote_unfit_params(&probe, abi);
      if (!mir_param_layout(&probe, abi, locs, first_slot, &n)) {
        return mir_trace_bail(ir_function, "sig:arg_layout");
      }
    }
  }
  if (ir_function->return_type_name && ir_function->return_type_name[0] &&
      strcmp(ir_function->return_type_name, "void") != 0 &&
      !mir_type_is_mir_value(generator, ir_function->return_type_name) &&
      !mir_type_is_indirect_aggregate(generator, ir_function->return_type_name)) {
    return mir_trace_bail(ir_function, "sig:return_nonscalar");
  }
  return 1;
}

static void mir_scan_global_write(CodeGenerator *generator,
                                  const IRFunction *ir_function,
                                  const IRInstruction *in,
                                  MirNameMap *defined, int *globals_ok) {
  if (ir_operand_is_symbol(&in->dest)) {
    int found = mir_name_map_has(defined, in->dest.name);
    int agg_addr_dest =
        !found &&
        (in->op == IR_OP_STORE ||
         (in->op == IR_OP_ASSIGN &&
          mir_indirect_source_is_supported(generator, ir_function,
                                           &in->lhs))) &&
        mir_name_is_global_aggregate(generator, ir_function, in->dest.name);
    if (!found && !agg_addr_dest &&
        mir_name_is_volatile_global_scalar(generator, in->dest.name)) {
      return;
    }
    if (!found && !agg_addr_dest &&
        !mir_name_is_global_scalar(generator, in->dest.name)) {
      mir_call_trace_named("global_write", in->dest.name);
      *globals_ok = 0;
      return;
    }
  }
}

static int mir_name_is_defined(const MirNameMap *defined, const char *name) {
  return mir_name_map_has(defined, name);
}

static int mir_global_aggregate_read_ok(CodeGenerator *generator,
                                        const IRFunction *ir_function,
                                        const IRInstruction *in,
                                        const IROperand *read) {
  if (!mir_name_is_global_aggregate(generator, ir_function, read->name)) {
    return 0;
  }
  if (read == &in->lhs &&
      (in->op == IR_OP_LOAD || in->op == IR_OP_PREFETCH ||
       in->op == IR_OP_RETURN)) {
    return 1;
  }
  if (in->op == IR_OP_BINARY && in->value_type &&
      in->value_type->kind == MTLC_TYPE_STRING) {
    return 1;
  }
  if (in->op != IR_OP_ASSIGN || read != &in->lhs) {
    return 0;
  }
  return mir_operand_struct_home_size(generator, ir_function, &in->dest) > 0 ||
         (ir_operand_is_symbol(&in->dest) &&
          mir_name_is_global_aggregate(generator, ir_function, in->dest.name));
}

static int mir_scan_global_reads(CodeGenerator *generator,
                                 const IRFunction *ir_function,
                                 const IRInstruction *in,
                                 const MirNameMap *defined) {
  const IROperand *reads[2] = {&in->lhs, &in->rhs};

  for (int k = 0; k < 2; k++) {
    const IROperand *read = reads[k];
    if (in->op == IR_OP_ADDRESS_OF && read == &in->lhs) {
      continue;
    }
    if (read->kind != IR_OPERAND_SYMBOL || !read->name ||
        mir_name_is_defined(defined, read->name) ||
        mir_name_is_global_scalar(generator, read->name) ||
        mir_name_is_volatile_global_scalar(generator, read->name)) {
      continue;
    }
    if (!mir_global_aggregate_read_ok(generator, ir_function, in, read)) {
      mir_call_trace_named("global_read", read->name);
      return 0;
    }
  }
  return 1;
}

static int mir_scan_global_arguments(CodeGenerator *generator,
                                     const IRFunction *ir_function,
                                     const IRInstruction *in,
                                     const MirNameMap *defined) {
  int is_call = in->op == IR_OP_CALL || in->op == IR_OP_CALL_INDIRECT;

  for (size_t a = 0; a < in->argument_count; a++) {
    const IROperand *arg = &in->arguments[a];
    if (arg->kind != IR_OPERAND_SYMBOL || !arg->name ||
        mir_name_is_defined(defined, arg->name) ||
        mir_name_is_global_scalar(generator, arg->name) ||
        mir_name_is_volatile_global_scalar(generator, arg->name)) {
      continue;
    }
    if (!is_call ||
        !mir_name_is_global_aggregate(generator, ir_function, arg->name)) {
      mir_call_trace_named("global_arg", arg->name);
      return 0;
    }
  }
  return 1;
}

static void mir_scan_global_operands(CodeGenerator *generator,
                                     const IRFunction *ir_function,
                                     MirNameMap *defined, int *globals_ok) {
  for (size_t i = 0; i < ir_function->instruction_count && *globals_ok; i++) {
    const IRInstruction *in = &ir_function->instructions[i];
    mir_scan_global_write(generator, ir_function, in, defined, globals_ok);
    if (*globals_ok &&
        (!mir_scan_global_reads(generator, ir_function, in, defined) ||
         !mir_scan_global_arguments(generator, ir_function, in, defined))) {
      *globals_ok = 0;
    }
  }
}

static int mir_gate_globals(CodeGenerator *generator,
                            IRFunction *ir_function) {
  MirNameMap defined = {0};
  MirFunction scratch_fn;
  memset(&scratch_fn, 0, sizeof(scratch_fn));
  int globals_ok = 1;
  for (size_t i = 0; i < ir_function->parameter_count; i++) {
    if (ir_function->parameter_names[i]) {
      mir_name_map_get_or_add(&defined, &scratch_fn,
                              ir_function->parameter_names[i], 0, MIR_RC_GP,
                              8);
    }
  }
  for (size_t i = 0; i < ir_function->instruction_count; i++) {
    const IRInstruction *in = &ir_function->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL && in->dest.kind == IR_OPERAND_SYMBOL &&
        in->dest.name) {
      mir_name_map_get_or_add(&defined, &scratch_fn, in->dest.name, 0,
                              MIR_RC_GP, 8);
    }
  }
  if (scratch_fn.has_error) {
    mir_name_map_destroy(&defined);
    mir_function_destroy(&scratch_fn);
    return mir_trace_bail(ir_function, "globals:lowering_error");
  }
  mir_scan_global_operands(generator, ir_function, &defined, &globals_ok);
  mir_name_map_destroy(&defined);
  mir_function_destroy(&scratch_fn);
  if (!globals_ok) {
    return mir_trace_bail(ir_function, "global_access");
  }
  return 1;
}

static int mir_name_holds_record_pointer(CodeGenerator *generator,
                                         const IRFunction *ir_function,
                                         const char *name) {
  return mir_name_is_string_local(generator, ir_function, name) ||
         mir_name_is_indirect_param(generator, ir_function, name);
}

static int mir_indirect_is_declared_or_addressed(const IRInstruction *in,
                                                 const IROperand *o) {
  return (in->op == IR_OP_DECLARE_LOCAL && o == &in->dest) ||
         (in->op == IR_OP_ADDRESS_OF && o == &in->lhs);
}

static int mir_indirect_is_call_struct_dest(CodeGenerator *generator,
                                            const IRFunction *ir_function,
                                            const IRInstruction *in,
                                            const IROperand *o) {
  return (in->op == IR_OP_CALL || in->op == IR_OP_CALL_INDIRECT) &&
         o == &in->dest &&
         mir_name_is_indirect_struct_local(generator, ir_function, o->name);
}

static int mir_indirect_is_whole_struct_assign(CodeGenerator *generator,
                                               const IRFunction *ir_function,
                                               const IRInstruction *in,
                                               const IROperand *o) {
  int lea_able =
      mir_operand_struct_home_size(generator, ir_function, &in->dest) > 0 ||
      (ir_operand_is_symbol(&in->dest) &&
       (mir_name_is_global_aggregate(generator, ir_function, in->dest.name) ||
        mir_name_is_indirect_param(generator, ir_function, in->dest.name)));

  return in->op == IR_OP_ASSIGN && (o == &in->dest || o == &in->lhs) &&
         lea_able &&
         mir_indirect_source_is_supported(generator, ir_function, &in->lhs);
}

static int mir_indirect_moves_record_pointer(CodeGenerator *generator,
                                             const IRFunction *ir_function,
                                             const IRInstruction *in,
                                             const IROperand *o) {
  int pointer_sized =
      in->rhs.kind == IR_OPERAND_INT && in->rhs.int_value == 8;
  int at_value_end = (in->op == IR_OP_STORE && o == &in->lhs) ||
                     (in->op == IR_OP_LOAD && o == &in->dest);

  return pointer_sized && at_value_end &&
         mir_name_holds_record_pointer(generator, ir_function, o->name);
}

static int mir_indirect_is_memory_address(CodeGenerator *generator,
                                          const IRFunction *ir_function,
                                          const IRInstruction *in,
                                          const IROperand *o) {
  int addressing = (in->op == IR_OP_LOAD && o == &in->lhs) ||
                   (in->op == IR_OP_STORE && o == &in->dest);

  return addressing &&
         mir_name_holds_record_pointer(generator, ir_function, o->name);
}

static int mir_indirect_operand_allowed(CodeGenerator *generator,
                                        const IRFunction *ir_function,
                                        const IRInstruction *in,
                                        const IROperand *o) {
  return mir_indirect_is_declared_or_addressed(in, o) ||
         (in->op == IR_OP_RETURN && o == &in->lhs &&
          mir_indirect_source_is_supported(generator, ir_function, &in->lhs)) ||
         mir_indirect_is_call_struct_dest(generator, ir_function, in, o) ||
         mir_indirect_is_whole_struct_assign(generator, ir_function, in, o) ||
         mir_indirect_moves_record_pointer(generator, ir_function, in, o) ||
         mir_indirect_is_memory_address(generator, ir_function, in, o);
}

static int mir_gate_indirect_operands(CodeGenerator *generator,
                                      const IRFunction *ir_function,
                                      const IRInstruction *in) {
  const IROperand *whole[3] = {&in->dest, &in->lhs, &in->rhs};

  for (int k = 0; k < 3; k++) {
    const IROperand *o = whole[k];
    if (o->kind != IR_OPERAND_SYMBOL || !o->name ||
        !mir_name_is_indirect_aggregate(generator, ir_function, o->name)) {
      continue;
    }
    if (!mir_indirect_operand_allowed(generator, ir_function, in, o)) {
      mir_call_trace_named("byname", o->name);
      return mir_trace_bail(ir_function, "indirect_agg_byname");
    }
  }
  return 1;
}

static int mir_gate_indirect_aggregate(CodeGenerator *generator,
                                       const IRFunction *ir_function,
                                       const IRInstruction *in) {
  {
    if (!mir_gate_indirect_operands(generator, ir_function, in)) {
      return 0;
    }
    for (size_t a = 0; a < in->argument_count; a++) {
      if (in->arguments[a].kind == IR_OPERAND_SYMBOL &&
          in->arguments[a].name &&
          mir_name_is_indirect_aggregate(generator, ir_function,
                                         in->arguments[a].name) &&
          !((in->op == IR_OP_CALL || in->op == IR_OP_CALL_INDIRECT) &&
            mir_indirect_source_is_supported(generator, ir_function,
                                             &in->arguments[a]))) {
        mir_call_trace_named("byname_arg", in->arguments[a].name);
        return mir_trace_bail(ir_function, "indirect_agg_byname");
      }
    }
  }
  return 1;
}

static int mir_function_is_eligible_inner(CodeGenerator *generator,
                                          IRFunction *ir_function);

static const char *mir_function_gpu_only_construct(const IRFunction *fn) {
  for (size_t i = 0; i < fn->instruction_count; i++) {
    const char *name = ir_gpu_only_construct_name(fn->instructions[i].op);
    if (name) {
      return name;
    }
  }
  return NULL;
}

static void mir_report_declined(CodeGenerator *generator,
                                const IRFunction *ir_function) {
  const char *name = ir_function->name ? ir_function->name : "?";
  const char *gpu_construct = mir_function_gpu_only_construct(ir_function);

  if (gpu_construct) {
    generator->has_user_error = 1;
    code_generator_set_error(
        generator,
        "'%s' in function '%s' runs on a GPU and has no CPU translation. "
        "Compile the module that defines this kernel with --emit-ptx "
        "(NVIDIA) or --emit-spirv (OpenCL), and keep it out of the host "
        "program",
        gpu_construct, name);
    return;
  }
  code_generator_set_error(
      generator, "Direct object backend cannot compile function '%s' (%s)",
      name, g_mir_last_bail);
}

static int mir_function_is_eligible(CodeGenerator *generator,
                                    IRFunction *ir_function) {
  g_mir_gate_reported = 0;
  g_mir_last_bail[0] = '\0';
  if (mir_function_is_eligible_inner(generator, ir_function)) {
    return 1;
  }
  if (!g_mir_gate_reported) {
    mir_trace_bail(ir_function, "unreported");
  }
  mir_report_declined(generator, ir_function);
  return 0;
}

static int mir_function_is_eligible_inner(CodeGenerator *generator,
                                          IRFunction *ir_function) {
  if (!generator || !ir_function) {
    return 0;
  }
  g_mir_gate_fn_size = 0;
  if (ir_explain_enabled()) {
    for (size_t i = 0; i < ir_function->instruction_count; i++) {
      if (ir_function->instructions[i].op != IR_OP_NOP) {
        g_mir_gate_fn_size++;
      }
    }
  }
  if (!mir_gate_signature(generator, ir_function) ||
      !mir_gate_globals(generator, ir_function)) {
    return 0;
  }

  for (size_t i = 0; i < ir_function->instruction_count; i++) {
    const IRInstruction *in = &ir_function->instructions[i];
    if (!mir_gate_indirect_aggregate(generator, ir_function, in)) {
      return 0;
    }
    {
      static int (*const GATES[])(CodeGenerator *, const IRFunction *,
                                  const IRInstruction *, size_t, int *) = {
          mir_gate_control, mir_gate_value,  mir_gate_arith,
          mir_gate_convert, mir_gate_memory, mir_gate_select,
          mir_gate_mac,     mir_gate_fill,   mir_gate_affine,
          mir_gate_vloop,   mir_gate_silu};
      size_t gate;
      int claimed = 0;
      for (gate = 0; gate < sizeof(GATES) / sizeof(GATES[0]); gate++) {
        int handled = 0;
        if (!GATES[gate](generator, ir_function, in, i, &handled)) {
          if (!g_mir_gate_reported) {
            static MTLC_THREAD_LOCAL char reason[48];
            snprintf(reason, sizeof(reason), "gate%u:op%d", (unsigned)gate,
                     (int)in->op);
            mir_trace_bail(ir_function, reason);
          }
          return 0;
        }
        if (handled) {
          claimed = 1;
          break;
        }
      }
      if (!claimed && !mir_gate_inline_kernel(ir_function, in)) {
        return 0;
      }
    }
  }
  if (mir_env_trace()) {
    fprintf(stderr, "MIR-OK\t%s\n",
            ir_function->name ? ir_function->name : "?");
  }
  if (ir_explain_enabled() && ir_function->name) {
    ir_explain_backend_function(ir_function->name,
                                mir_function_filename(ir_function), 1, NULL,
                                g_mir_gate_fn_size);
  }
  if (ir_machine_collecting() && ir_function->name) {
    ir_machine_note_backend(ir_function->name,
                            mir_function_filename(ir_function),
                            (long long)g_mir_gate_fn_size, 1);
  }
  return 1;
}

static int mir_emit1(MirFunction *fn, MirOpcode op, MirOperand dst,
                     MirOperand a, MirOperand b, int width, int is_unsigned,
                     unsigned char cc) {
  MirInst in;
  memset(&in, 0, sizeof(in));
  in.op = op;
  in.dst = dst;
  in.a = a;
  in.b = b;
  in.width = width;
  in.is_unsigned = is_unsigned;
  in.cc = cc;
  in.ir_index = -1;
  return mir_emit(fn, &in);
}

static int mir_emit_bf16_narrow(MirFunction *fn, MirVregId gbits,
                                MirVregId gdst) {
  MirVregId glsb = mir_new_vreg(fn, MIR_RC_GP, 8);
  MirVregId gbias = mir_new_vreg(fn, MIR_RC_GP, 8);
  MirVregId gtmp = mir_new_vreg(fn, MIR_RC_GP, 8);
  MirVregId gnan = mir_new_vreg(fn, MIR_RC_GP, 8);
  MirVregId gabs = mir_new_vreg(fn, MIR_RC_GP, 8);
  MirVregId gcond = mir_new_vreg(fn, MIR_RC_GP, 8);
  unsigned char cc = 0;
  if (glsb == MIR_VREG_NONE || gbias == MIR_VREG_NONE ||
      gtmp == MIR_VREG_NONE || gnan == MIR_VREG_NONE ||
      gabs == MIR_VREG_NONE || gcond == MIR_VREG_NONE ||
      !mir_setcc_opcode(">", 1, &cc)) {
    fn->has_error = 1;
    return 0;
  }
  return mir_emit1(fn, MIR_SHR, mir_op_vreg(glsb), mir_op_vreg(gbits),
                   mir_op_imm(16), 8, 1, 0) &&
         mir_emit1(fn, MIR_AND, mir_op_vreg(glsb), mir_op_vreg(glsb),
                   mir_op_imm(1), 8, 0, 0) &&
         mir_emit1(fn, MIR_MOV, mir_op_vreg(gbias), mir_op_imm(0x7FFF),
                   mir_op_none(), 8, 0, 0) &&
         mir_emit1(fn, MIR_ADD, mir_op_vreg(gbias), mir_op_vreg(gbias),
                   mir_op_vreg(glsb), 8, 0, 0) &&
         mir_emit1(fn, MIR_ADD, mir_op_vreg(gtmp), mir_op_vreg(gbits),
                   mir_op_vreg(gbias), 8, 0, 0) &&
         mir_emit1(fn, MIR_SHR, mir_op_vreg(gtmp), mir_op_vreg(gtmp),
                   mir_op_imm(16), 8, 1, 0) &&
         mir_emit1(fn, MIR_SHR, mir_op_vreg(gnan), mir_op_vreg(gbits),
                   mir_op_imm(16), 8, 1, 0) &&
         mir_emit1(fn, MIR_AND, mir_op_vreg(gnan), mir_op_vreg(gnan),
                   mir_op_imm(0xFF80), 8, 0, 0) &&
         mir_emit1(fn, MIR_OR, mir_op_vreg(gnan), mir_op_vreg(gnan),
                   mir_op_imm(0x40), 8, 0, 0) &&
         mir_emit1(fn, MIR_AND, mir_op_vreg(gabs), mir_op_vreg(gbits),
                   mir_op_imm(0x7FFFFFFF), 8, 0, 0) &&
         mir_emit1(fn, MIR_SETCC, mir_op_vreg(gcond), mir_op_vreg(gabs),
                   mir_op_imm(0x7F800000), 8, 1, cc) &&
         mir_emit1(fn, MIR_MOV, mir_op_vreg(gdst), mir_op_vreg(gtmp),
                   mir_op_none(), 8, 0, 0) &&
         mir_emit1(fn, MIR_CMOV, mir_op_vreg(gdst), mir_op_vreg(gcond),
                   mir_op_vreg(gnan), 8, 0, 0);
}

static MirVregId mir_iconst_lookup(MirFunction *fn, int64_t value) {
  for (size_t i = 0; i < fn->iconst_count; i++) {
    if (fn->iconsts[i].value == value) {
      return fn->iconsts[i].vreg;
    }
  }
  return MIR_VREG_NONE;
}

static int mir_iconst_reserve(MirFunction *fn) {
  MirIConst *grown;
  size_t nc;

  if (fn->iconst_count < fn->iconst_capacity) {
    return 1;
  }
  nc = fn->iconst_capacity ? fn->iconst_capacity * 2 : 8;
  grown = (MirIConst *)realloc(fn->iconsts, nc * sizeof(MirIConst));
  if (!grown) {
    return 0;
  }
  fn->iconsts = grown;
  fn->iconst_capacity = nc;
  return 1;
}

static void mir_iconst_note(MirFunction *fn, int64_t value, MirVregId vreg) {
  fn->iconsts[fn->iconst_count].value = value;
  fn->iconsts[fn->iconst_count].vreg = vreg;
  fn->iconst_count++;
}

static int mir_iconst_add(MirFunction *fn, int64_t value) {
  MirVregId v;

  if (mir_iconst_lookup(fn, value) != MIR_VREG_NONE) {
    return 1;
  }
  if (!mir_iconst_reserve(fn)) {
    fn->has_error = 1;
    return 0;
  }
  v = mir_new_vreg(fn, MIR_RC_GP, 8);
  if (v == MIR_VREG_NONE) {
    return 0;
  }
  mir_iconst_note(fn, value, v);
  return mir_emit1(fn, MIR_MOV, mir_op_vreg(v), mir_op_imm(value),
                   mir_op_none(), 8, 0, 0);
}

static MirOperand mir_iconst_operand(MirFunction *fn, int64_t value) {
  MirVregId v = mir_iconst_lookup(fn, value);
  return (v != MIR_VREG_NONE) ? mir_op_vreg(v) : mir_op_imm(value);
}

static int mir_divmod_magic(int64_t C, int uns, int64_t *Mout) {
  CgStrengthRewrite rw;
  if (!cg_strength_classify('/', C, uns, &rw) || rw.kind != CG_SR_DIV_MAGIC) {
    return 0;
  }
  *Mout = rw.magic;
  return 1;
}

static int mir_divmod_value_in_reg(MirFunction *fn, MirOperand a,
                                   MirOperand *out) {
  MirVregId av;

  if (a.kind == MIR_OPK_VREG) {
    *out = a;
    return 1;
  }
  av = mir_new_vreg(fn, MIR_RC_GP, 8);
  if (av == MIR_VREG_NONE ||
      !mir_emit1(fn, MIR_MOV, mir_op_vreg(av), a, mir_op_none(), 8, 0, 0)) {
    return 0;
  }
  *out = mir_op_vreg(av);
  return 1;
}

static int mir_divmod_shift_for(uint64_t magnitude) {
  int k = 0;

  for (uint64_t t = magnitude; t > 1; t >>= 1) {
    k++;
  }
  return k;
}

static int mir_emit_pow2_quotient_signed(MirFunction *fn, MirOperand Q,
                                         MirOperand A, int k, int64_t C) {
  MirVregId t1 = mir_new_vreg(fn, MIR_RC_GP, 8);
  MirVregId t2 = mir_new_vreg(fn, MIR_RC_GP, 8);

  if (t1 == MIR_VREG_NONE || t2 == MIR_VREG_NONE) {
    return 0;
  }
  if (k == 1) {
    if (!mir_emit1(fn, MIR_SHR, mir_op_vreg(t2), A, mir_op_imm(63), 8, 1, 0)) {
      return 0;
    }
  } else if (!mir_emit1(fn, MIR_SAR, mir_op_vreg(t1), A, mir_op_imm(63), 8, 0,
                        0) ||
             !mir_emit1(fn, MIR_SHR, mir_op_vreg(t2), mir_op_vreg(t1),
                        mir_op_imm(64 - k), 8, 1, 0)) {
    return 0;
  }
  if (!mir_emit1(fn, MIR_ADD, Q, A, mir_op_vreg(t2), 8, 0, 0) ||
      !mir_emit1(fn, MIR_SAR, Q, Q, mir_op_imm(k), 8, 0, 0)) {
    return 0;
  }
  return C >= 0 || mir_emit1(fn, MIR_NEG, Q, Q, mir_op_none(), 8, 0, 0);
}

static int mir_emit_magic_quotient_unsigned(MirFunction *fn, MirOperand Q,
                                            MirOperand A, uint64_t ad) {
  uint64_t M;
  int s;
  int add;
  MirVregId tv;
  MirVregId d1;

  cg_magic_u64(ad, &M, &s, &add);
  tv = mir_new_vreg(fn, MIR_RC_GP, 8);
  if (tv == MIR_VREG_NONE ||
      !mir_emit1(fn, MIR_MULHI, mir_op_vreg(tv), A,
                 mir_iconst_operand(fn, (int64_t)M), 8, 1, 0)) {
    return 0;
  }
  if (!add) {
    return mir_emit1(fn, MIR_SHR, Q, mir_op_vreg(tv), mir_op_imm(s), 8, 1, 0);
  }
  d1 = mir_new_vreg(fn, MIR_RC_GP, 8);
  return d1 != MIR_VREG_NONE &&
         mir_emit1(fn, MIR_SUB, mir_op_vreg(d1), A, mir_op_vreg(tv), 8, 0, 0) &&
         mir_emit1(fn, MIR_SHR, mir_op_vreg(d1), mir_op_vreg(d1),
                   mir_op_imm(1), 8, 1, 0) &&
         mir_emit1(fn, MIR_ADD, mir_op_vreg(d1), mir_op_vreg(d1),
                   mir_op_vreg(tv), 8, 0, 0) &&
         mir_emit1(fn, MIR_SHR, Q, mir_op_vreg(d1), mir_op_imm(s - 1), 8, 1,
                   0);
}

static int mir_emit_magic_quotient_signed(MirFunction *fn, MirOperand Q,
                                          MirOperand A, int64_t C) {
  int64_t M;
  int s;
  MirVregId sb;

  cg_magic_s64(C, &M, &s);
  if (!mir_emit1(fn, MIR_MULHI, Q, A, mir_iconst_operand(fn, M), 8, 0, 0)) {
    return 0;
  }
  if (C > 0 && M < 0) {
    if (!mir_emit1(fn, MIR_ADD, Q, Q, A, 8, 0, 0)) {
      return 0;
    }
  } else if (C < 0 && M > 0) {
    if (!mir_emit1(fn, MIR_SUB, Q, Q, A, 8, 0, 0)) {
      return 0;
    }
  }
  if (s > 0 && !mir_emit1(fn, MIR_SAR, Q, Q, mir_op_imm(s), 8, 0, 0)) {
    return 0;
  }
  sb = mir_new_vreg(fn, MIR_RC_GP, 8);
  return sb != MIR_VREG_NONE &&
         mir_emit1(fn, MIR_SHR, mir_op_vreg(sb), Q, mir_op_imm(63), 8, 1, 0) &&
         mir_emit1(fn, MIR_ADD, Q, Q, mir_op_vreg(sb), 8, 0, 0);
}

static int mir_emit_times_constant(MirFunction *fn, MirOperand dst,
                                   MirOperand Q, int64_t C) {
  MirVregId cv;

  if (C >= INT32_MIN && C <= INT32_MAX) {
    return mir_emit1(fn, MIR_IMUL, dst, Q, mir_op_imm(C), 8, 0, 0);
  }
  cv = mir_new_vreg(fn, MIR_RC_GP, 8);
  return cv != MIR_VREG_NONE &&
         mir_emit1(fn, MIR_MOV, mir_op_vreg(cv), mir_op_imm(C), mir_op_none(),
                   8, 0, 0) &&
         mir_emit1(fn, MIR_IMUL, dst, Q, mir_op_vreg(cv), 8, 0, 0);
}

static int mir_emit_remainder(MirFunction *fn, MirOperand dst, MirOperand A,
                              MirOperand Q, int64_t C) {
  MirVregId mv = mir_new_vreg(fn, MIR_RC_GP, 8);

  if (mv == MIR_VREG_NONE ||
      !mir_emit_times_constant(fn, mir_op_vreg(mv), Q, C)) {
    return 0;
  }
  return mir_emit1(fn, MIR_SUB, dst, A, mir_op_vreg(mv), 8, 0, 0);
}

static int mir_emit_quotient(MirFunction *fn, MirOperand Q, MirOperand A,
                             int64_t C, int uns) {
  uint64_t ad = uns ? (uint64_t)C : (uint64_t)(C < 0 ? -C : C);
  int is_pow2 = (ad & (ad - 1)) == 0;

  if (is_pow2 && uns) {
    return mir_emit1(fn, MIR_SHR, Q, A, mir_op_imm(mir_divmod_shift_for(ad)), 8,
                     1, 0);
  }
  if (is_pow2) {
    return mir_emit_pow2_quotient_signed(fn, Q, A,
                                         mir_divmod_shift_for(ad), C);
  }
  if (uns) {
    return mir_emit_magic_quotient_unsigned(fn, Q, A, ad);
  }
  return mir_emit_magic_quotient_signed(fn, Q, A, C);
}

static int mir_emit_const_divmod(MirFunction *fn, MirOperand dst, MirOperand a,
                                 int64_t C, int uns, int mod) {
  MirOperand A;
  MirOperand Q;
  MirVregId qv;
  int q_in_dst;

  if (C == 0) {
    return 0;
  }
  if (!mir_divmod_value_in_reg(fn, a, &A)) {
    return 0;
  }
  if (C == 1) {
    return mir_emit1(fn, MIR_MOV, dst, mod ? mir_op_imm(0) : A, mir_op_none(),
                     8, 0, 0);
  }
  if (!uns && C == -1) {
    if (mod) {
      return mir_emit1(fn, MIR_MOV, dst, mir_op_imm(0), mir_op_none(), 8, 0, 0);
    }
    return mir_emit1(fn, MIR_NEG, dst, A, mir_op_none(), 8, 0, 0);
  }
  q_in_dst = !mod && dst.kind == MIR_OPK_VREG &&
             !(A.kind == MIR_OPK_VREG && A.vreg == dst.vreg);
  qv = q_in_dst ? dst.vreg : mir_new_vreg(fn, MIR_RC_GP, 8);
  if (qv == MIR_VREG_NONE) {
    return 0;
  }
  Q = q_in_dst ? dst : mir_op_vreg(qv);
  if (!mir_emit_quotient(fn, Q, A, C, uns)) {
    return 0;
  }
  if (!mod) {
    return q_in_dst ? 1
                    : mir_emit1(fn, MIR_MOV, dst, Q, mir_op_none(), 8, 0, 0);
  }
  return mir_emit_remainder(fn, dst, A, Q, C);
}

int mir_probe_const_divmod(MirFunction *fn, MirVregId dst, MirVregId a,
                           int64_t C, int uns, int mod) {
  return mir_emit_const_divmod(fn, mir_op_vreg(dst), mir_op_vreg(a), C, uns,
                               mod);
}

static int mir_emit_global_flush_names(MirFunction *fn, CodeGenerator *g,
                                       MirNameMap *map, const char **names,
                                       size_t count) {
  for (size_t i = 0; i < count; i++) {
    const char *name = names[i];
    const CgSym *s = code_generator_lookup_symbol(g, name);
    int size = s ? code_generator_binary_resolved_type_scalar_size(s->type) : 0;
    if (size != 1 && size != 2 && size != 4 && size != 8) {
      fn->has_error = 1;
      return 0;
    }
    MirVregId v = mir_name_map_get_or_add(map, fn, name, 0, MIR_RC_GP, 8);
    if (v == MIR_VREG_NONE) {
      return 0;
    }
    if (!mir_emit1(fn, MIR_STORE_GLOBAL, mir_op_none(), mir_op_symbol(name),
                   mir_op_vreg(v), size, 0, 0)) {
      return 0;
    }
  }
  return 1;
}

static int mir_emit_global_reload_names(MirFunction *fn, CodeGenerator *g,
                                        MirNameMap *map, const char **names,
                                        size_t count) {
  for (size_t i = 0; i < count; i++) {
    const char *name = names[i];
    const CgSym *s = code_generator_lookup_symbol(g, name);
    int size = s ? code_generator_binary_resolved_type_scalar_size(s->type) : 0;
    if (size != 1 && size != 2 && size != 4 && size != 8) {
      fn->has_error = 1;
      return 0;
    }
    int is_signed =
        code_generator_binary_resolved_type_is_signed_integer(s->type);
    int fbits = code_generator_binary_resolved_type_float_bits(s->type);
    MirVregId v = mir_name_map_get_or_add(map, fn, name, 0,
                                          fbits ? MIR_RC_XMM : MIR_RC_GP,
                                          fbits ? fbits / 8 : 8);
    if (v == MIR_VREG_NONE) {
      return 0;
    }
    if (!mir_emit1(fn, MIR_LOAD_GLOBAL, mir_op_vreg(v), mir_op_symbol(name),
                   mir_op_none(), size, is_signed ? 0 : 1, 0)) {
      return 0;
    }
  }
  return 1;
}

static int mir_global_writes_through(const MirGlobalWriteback *wb, size_t j) {
  return wb->through_all || (j < 64 && ((wb->through >> j) & 1ull));
}

static int mir_global_is_pending(const MirFunction *fn,
                                 const MirGlobalWriteback *wb, size_t j) {
  if (mir_global_writes_through(wb, j)) {
    return 0;
  }
  if (!wb->dirty || fn->cur_ir_index < 0 || j >= 64) {
    return 1;
  }
  return (int)((wb->dirty[fn->cur_ir_index] >> j) & 1ull);
}

static const char *mir_new_copy_label(MirFunction *fn);

static int mir_global_is_shadowed(const MirGlobalWriteback *wb, size_t j) {
  return j < 64 && ((wb->shadowed >> j) & 1ull);
}

static int mir_emit_global_shadow_sync(MirFunction *fn, MirNameMap *map,
                                       const MirGlobalWriteback *wb,
                                       const char *name) {
  for (size_t j = 0; wb->shadowed && j < wb->count && j < 64; j++) {
    if (mir_global_is_shadowed(wb, j) && strcmp(wb->names[j], name) == 0) {
      MirVregId v = mir_name_map_get_or_add(map, fn, name, 0, MIR_RC_GP, 8);
      return v != MIR_VREG_NONE &&
             mir_emit1(fn, MIR_MOV, mir_op_vreg(wb->shadow[j]), mir_op_vreg(v),
                       mir_op_none(), 8, 0, 0);
    }
  }
  return 1;
}

static int mir_emit_global_shadow_resync(MirFunction *fn, MirNameMap *map,
                                         const MirGlobalWriteback *wb,
                                         const char *name) {
  const IRFunction *irf = fn->ir_function;

  if (irf && fn->cur_ir_index >= 0 &&
      irf->instructions[fn->cur_ir_index].op == IR_OP_RETURN) {
    return 1;
  }
  return mir_emit_global_shadow_sync(fn, map, wb, name);
}

static int mir_emit_global_pending_store(MirFunction *fn, CodeGenerator *g,
                                         MirNameMap *map,
                                         const MirGlobalWriteback *wb,
                                         size_t j) {
  const char *name = wb->names[j];
  const char *unchanged;
  MirVregId v;

  if (!mir_global_is_shadowed(wb, j)) {
    return mir_emit_global_flush_names(fn, g, map, &name, 1);
  }
  if (wb->dirty_always && fn->cur_ir_index >= 0 &&
      ((wb->dirty_always[fn->cur_ir_index] >> j) & 1ull)) {
    return mir_emit_global_flush_names(fn, g, map, &name, 1) &&
           mir_emit_global_shadow_resync(fn, map, wb, name);
  }
  v = mir_name_map_get_or_add(map, fn, name, 0, MIR_RC_GP, 8);
  unchanged = mir_new_copy_label(fn);
  return v != MIR_VREG_NONE && unchanged &&
         mir_emit1(fn, MIR_CMPBR, mir_op_label(unchanged), mir_op_vreg(v),
                   mir_op_vreg(wb->shadow[j]), 8, 1, 0x84) &&
         mir_emit_global_flush_names(fn, g, map, &name, 1) &&
         mir_emit1(fn, MIR_LABEL, mir_op_label(unchanged), mir_op_none(),
                   mir_op_none(), 8, 0, 0) &&
         mir_emit_global_shadow_resync(fn, map, wb, name);
}

static int mir_emit_global_writebacks(MirFunction *fn, CodeGenerator *g,
                                      MirNameMap *map,
                                      const MirGlobalWriteback *wb) {
  if (!wb) {
    return 1;
  }
  for (size_t j = 0; j < wb->count; j++) {
    if (mir_global_is_pending(fn, wb, j) &&
        !mir_emit_global_pending_store(fn, g, map, wb, j)) {
      return 0;
    }
  }
  return 1;
}

static int mir_instruction_assigns_symbol(const IRInstruction *in) {
  return ir_operand_is_symbol(&in->dest) && in->op != IR_OP_DECLARE_LOCAL &&
         in->op != IR_OP_STORE;
}

static int mir_emit_global_write_through(MirFunction *fn, CodeGenerator *g,
                                         MirNameMap *map,
                                         const MirGlobalWriteback *wb,
                                         const IRInstruction *in) {
  if (!mir_instruction_assigns_symbol(in)) {
    return 1;
  }
  for (size_t j = 0; j < wb->count; j++) {
    if (strcmp(wb->names[j], in->dest.name) == 0) {
      return !mir_global_writes_through(wb, j) ||
             mir_emit_global_flush_names(fn, g, map, &wb->names[j], 1);
    }
  }
  return 1;
}

static int mir_emit_global_alias_flush(MirFunction *fn, CodeGenerator *g,
                                       MirNameMap *map,
                                       const MirGlobalWriteback *wb) {
  if (!wb) {
    return 1;
  }
  for (size_t i = 0; i < wb->at_count; i++) {
    size_t written = wb->count;
    for (size_t j = 0; j < wb->count; j++) {
      if (strcmp(wb->names[j], wb->at[i]) == 0) {
        written = j;
        break;
      }
    }
    if (written == wb->count) {
      continue;
    }
    if (!mir_global_is_pending(fn, wb, written)) {
      continue;
    }
    if (!mir_emit_global_pending_store(fn, g, map, wb, written)) {
      return 0;
    }
  }
  return 1;
}

static int *mir_global_branch_targets(const IRFunction *irf) {
  size_t n = irf->instruction_count;
  int *target = (int *)malloc(n * sizeof(*target));
  if (!target) {
    return NULL;
  }
  for (size_t i = 0; i < n; i++) {
    const IRInstruction *in = &irf->instructions[i];
    target[i] = -1;
    if ((in->op == IR_OP_JUMP || in->op == IR_OP_BRANCH_ZERO ||
         in->op == IR_OP_BRANCH_EQ) &&
        in->text) {
      for (size_t k = 0; k < n; k++) {
        const IRInstruction *lk = &irf->instructions[k];
        if (lk->op == IR_OP_LABEL && lk->text &&
            strcmp(lk->text, in->text) == 0) {
          target[i] = (int)k;
          break;
        }
      }
      if (target[i] < 0) {
        free(target);
        return NULL;
      }
    }
  }
  return target;
}

static unsigned long long mir_global_dirty_after(const IRInstruction *in,
                                                 const char **names,
                                                 size_t count,
                                                 unsigned long long s) {
  if (in->op == IR_OP_CALL || in->op == IR_OP_CALL_INDIRECT ||
      in->op == IR_OP_INLINE_ASM) {
    s = 0;
  }
  if (mir_instruction_assigns_symbol(in)) {
    for (size_t j = 0; j < count; j++) {
      if (strcmp(names[j], in->dest.name) == 0) {
        return s | (1ull << j);
      }
    }
  }
  return s;
}

static int mir_global_dirty_meet(unsigned long long *slot,
                                 unsigned long long s, int on_every_path) {
  unsigned long long merged = on_every_path ? (*slot & s) : (*slot | s);
  if (merged == *slot) {
    return 0;
  }
  *slot = merged;
  return 1;
}

static unsigned long long *mir_global_dirty_states(const IRFunction *irf,
                                                   const int *target,
                                                   const char **names,
                                                   size_t count,
                                                   int on_every_path) {
  size_t n = irf->instruction_count;
  unsigned long long *mask = (unsigned long long *)calloc(n, sizeof(*mask));
  int changed = 1;

  if (!mask) {
    return NULL;
  }
  for (size_t i = 1; on_every_path && i < n; i++) {
    mask[i] = ~0ull;
  }
  while (changed) {
    changed = 0;
    for (size_t i = 0; i < n; i++) {
      const IRInstruction *in = &irf->instructions[i];
      unsigned long long s = mir_global_dirty_after(in, names, count, mask[i]);
      if (in->op == IR_OP_RETURN) {
        continue;
      }
      if (target[i] >= 0) {
        changed |= mir_global_dirty_meet(&mask[target[i]], s, on_every_path);
        if (in->op == IR_OP_JUMP) {
          continue;
        }
      }
      if (i + 1 < n) {
        changed |= mir_global_dirty_meet(&mask[i + 1], s, on_every_path);
      }
    }
  }
  return mask;
}

static unsigned long long *mir_compute_global_dirty_masks(
    const IRFunction *irf, MirGlobalWriteback *wb) {
  size_t n = irf->instruction_count;
  int *target;
  unsigned long long *may;
  unsigned long long *must;

  if (wb->count == 0) {
    return NULL;
  }
  wb->through_all = 1;
  if (n == 0 || wb->count > 64) {
    return NULL;
  }
  target = mir_global_branch_targets(irf);
  may = target ? mir_global_dirty_states(irf, target, wb->names, wb->count, 0)
               : NULL;
  must = may ? mir_global_dirty_states(irf, target, wb->names, wb->count, 1)
             : NULL;
  if (must) {
    wb->through_all = 0;
    wb->dirty_always = must;
    for (size_t i = 0; i < n; i++) {
      wb->through |= may[i] & ~must[i];
    }
  } else {
    free(may);
    may = NULL;
  }
  free(target);
  return may;
}

static int mir_emit_global_reloads_except(MirFunction *fn, CodeGenerator *g,
                                          MirNameMap *map,
                                          const MirGlobalWriteback *wb,
                                          const char *except) {
  if (!wb) {
    return 1;
  }
  for (size_t i = 0; i < wb->all_count; i++) {
    if (except && wb->all[i] && strcmp(wb->all[i], except) == 0) {
      continue;
    }
    if (!mir_emit_global_reload_names(fn, g, map, &wb->all[i], 1) ||
        !mir_emit_global_shadow_sync(fn, map, wb, wb->all[i])) {
      return 0;
    }
  }
  return 1;
}

static int mir_emit_global_alias_reloads(MirFunction *fn, CodeGenerator *g,
                                         MirNameMap *map,
                                         const MirGlobalWriteback *wb) {
  for (size_t i = 0; i < wb->at_count; i++) {
    if (!mir_emit_global_reload_names(fn, g, map, &wb->at[i], 1) ||
        !mir_emit_global_shadow_sync(fn, map, wb, wb->at[i])) {
      return 0;
    }
  }
  return 1;
}

static int mir_instruction_writes_symbol(const IRInstruction *in,
                                         const char *name) {
  if (!in || in->op == IR_OP_DECLARE_LOCAL || in->op == IR_OP_NOP) {
    return 0;
  }
  return name && ir_operand_is_symbol(&in->dest) &&
         strcmp(in->dest.name, name) == 0;
}

static const char *mir_known_function_pointer_target(CodeGenerator *g,
                                                     const IRFunction *irf,
                                                     size_t before,
                                                     const char *name) {
  if (!g || !irf || !name) {
    return NULL;
  }
  int is_param = 0;
  const MtlcType *ft = mir_local_or_param_type(g, irf, name, &is_param);
  if (!ft || is_param || ft->kind != MTLC_TYPE_FUNCTION_POINTER) {
    return NULL;
  }

  const char *target = NULL;
  int writes = 0;
  for (size_t i = 0; i < before && i < irf->instruction_count; i++) {
    const IRInstruction *in = &irf->instructions[i];
    if (!mir_instruction_writes_symbol(in, name)) {
      continue;
    }
    writes++;
    if (writes > 1 || in->op != IR_OP_ADDRESS_OF ||
        mir_addressof_kind(g, irf, in) != MIR_ADDROF_FUNCTION) {
      return NULL;
    }
    target = in->lhs.name;
  }
  return writes == 1 ? target : NULL;
}

static int mir_ir_function_may_write_global(CodeGenerator *g,
                                            const IRFunction *irf) {
  if (!g || !irf) {
    return 1;
  }
  for (size_t i = 0; i < irf->instruction_count; i++) {
    const IRInstruction *in = &irf->instructions[i];
    switch (in->op) {
    case IR_OP_CALL:
    case IR_OP_CALL_INDIRECT:
    case IR_OP_INLINE_ASM:
    case IR_OP_NEW:
    case IR_OP_STORE:
      return 1;
    default:
      break;
    }
    if (ir_operand_is_symbol(&in->dest) &&
        !mir_local_or_param_type(g, irf, in->dest.name, NULL) &&
        mir_name_is_global_scalar(g, in->dest.name)) {
      return 1;
    }
  }
  return 0;
}

static int mir_address_only_feeds_calls(const IRFunction *irf,
                                        const IRInstruction *take) {
  const char *temp;
  if (take->dest.kind != IR_OPERAND_TEMP || !take->dest.name) {
    return 0;
  }
  temp = take->dest.name;
  for (size_t j = 0; j < irf->instruction_count; j++) {
    const IRInstruction *u = &irf->instructions[j];
    int is_call = u->op == IR_OP_CALL || u->op == IR_OP_CALL_INDIRECT;
    if (u == take) {
      continue;
    }
    if (mir_operand_names_temp(&u->dest, temp) ||
        mir_operand_names_temp(&u->lhs, temp) ||
        mir_operand_names_temp(&u->rhs, temp)) {
      return 0;
    }
    for (size_t a = 0; a < u->argument_count; a++) {
      if (mir_operand_names_temp(&u->arguments[a], temp) && !is_call) {
        return 0;
      }
    }
  }
  return 1;
}

static int mir_call_may_write_globals(CodeGenerator *g, const IRFunction *irf,
                                      size_t index,
                                      const IRInstruction *in) {
  if (!g || !irf || !in) {
    return 1;
  }
  const char *target = NULL;
  if (in->op == IR_OP_CALL) {
    target = in->text;
  } else if (in->op == IR_OP_CALL_INDIRECT &&
             ir_operand_is_symbol(&in->lhs)) {
    target = mir_known_function_pointer_target(g, irf, index, in->lhs.name);
  }
  if (!target || !target[0]) {
    return 1;
  }
  IRFunction *target_ir = mir_find_ir_function_named(g, target);
  return !target_ir || mir_ir_function_may_write_global(g, target_ir);
}

#define MIR_STRUCT_COPY_UNROLL_MAX 128
#define MIR_STRUCT_COPY_LOADS_FIRST_MAX 64

static int mir_emit_small_struct_copy(MirFunction *fn, MirVregId dst_base,
                                      MirVregId src_base, int size) {
  MirVregId words[MIR_STRUCT_COPY_LOADS_FIRST_MAX];
  int widths[MIR_STRUCT_COPY_LOADS_FIRST_MAX];
  int count = 0;
  for (int k = 0; k < size;) {
    int rem = size - k;
    int w = rem >= 8 ? 8 : (rem >= 4 ? 4 : (rem >= 2 ? 2 : 1));
    MirVregId tmp = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (tmp == MIR_VREG_NONE ||
        !mir_emit1(fn, MIR_MOV, mir_op_vreg(tmp),
                   mir_op_mem_vreg(src_base, MIR_VREG_NONE, 1, k),
                   mir_op_none(), w, 1, 0)) {
      return 0;
    }
    words[count] = tmp;
    widths[count] = w;
    count++;
    k += w;
  }
  for (int i = 0, k = 0; i < count; i++) {
    if (!mir_emit1(fn, MIR_MOV, mir_op_mem_vreg(dst_base, MIR_VREG_NONE, 1, k),
                   mir_op_vreg(words[i]), mir_op_none(), widths[i], 1, 0)) {
      return 0;
    }
    k += widths[i];
  }
  return 1;
}

static int mir_emit_struct_copy(MirFunction *fn, MirVregId dst_base,
                                MirVregId src_base, int size) {
  if (size <= MIR_STRUCT_COPY_LOADS_FIRST_MAX) {
    return mir_emit_small_struct_copy(fn, dst_base, src_base, size);
  }
  if (size > MIR_STRUCT_COPY_UNROLL_MAX) {
    const BinaryAbi *abi = code_generator_binary_active_abi();
    if (abi && abi->int_param_count >= 3) {
      return mir_emit1(fn, MIR_MOV,
                       mir_op_phys(abi->int_param_registers[0], MIR_RC_GP),
                       mir_op_vreg(dst_base), mir_op_none(), 8, 0, 0) &&
             mir_emit1(fn, MIR_MOV,
                       mir_op_phys(abi->int_param_registers[1], MIR_RC_GP),
                       mir_op_vreg(src_base), mir_op_none(), 8, 0, 0) &&
             mir_emit1(fn, MIR_MOV,
                       mir_op_phys(abi->int_param_registers[2], MIR_RC_GP),
                       mir_op_imm(size), mir_op_none(), 8, 0, 0) &&
             mir_emit1(fn, MIR_REP_MOVSB, mir_op_symbol("memcpy"),
                       mir_op_none(), mir_op_none(), 8, 0, 0);
    }
  }
  for (int k = 0; k < size;) {
    int rem = size - k;
    int w = rem >= 8 ? 8 : (rem >= 4 ? 4 : (rem >= 2 ? 2 : 1));
    MirVregId tmp = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (tmp == MIR_VREG_NONE) {
      return 0;
    }
    MirOperand src_mem = mir_op_mem_vreg(src_base, MIR_VREG_NONE, 1, k);
    MirOperand dst_mem = mir_op_mem_vreg(dst_base, MIR_VREG_NONE, 1, k);
    if (!mir_emit1(fn, MIR_MOV, mir_op_vreg(tmp), src_mem, mir_op_none(), w, 1,
                   0) ||
        !mir_emit1(fn, MIR_MOV, dst_mem, mir_op_vreg(tmp), mir_op_none(), w, 1,
                   0)) {
      return 0;
    }
    k += w;
  }
  return 1;
}

static MirVregId mir_emit_indirect_source_addr(MirFunction *fn,
                                               CodeGenerator *g,
                                               BinaryFunctionContext *ctx,
                                               MirNameMap *map,
                                               const IRFunction *irf,
                                               const IROperand *op, int sz) {
  MirVregId base = mir_new_vreg(fn, MIR_RC_GP, 8);
  if (base == MIR_VREG_NONE) {
    return MIR_VREG_NONE;
  }
  if (op->kind == IR_OPERAND_STRING) {
    const char *s = op->name ? op->name : "";
    MirOperand lit = mir_op_symbol(s);
    lit.imm = (long long)ir_operand_string_length(op);
    if (!mir_emit1(fn, MIR_LEA_STRLIT, mir_op_vreg(base), lit,
                   mir_op_none(), 8, 0, 0)) {
      return MIR_VREG_NONE;
    }
    return base;
  }
  if (op->kind == IR_OPERAND_SYMBOL && op->name &&
      mir_name_is_global_aggregate(g, irf, op->name)) {
    const CgSym *s =
        g->ir_program ? code_generator_lookup_symbol(g, op->name) : NULL;
    int is_extern = (s && s->is_extern) ? 1 : 0;
    if (!mir_emit1(fn, MIR_LEA_GLOBAL, mir_op_vreg(base),
                   mir_op_symbol(op->name), mir_op_none(), 8, is_extern, 0)) {
      return MIR_VREG_NONE;
    }
    return base;
  }
  MirOperand v = mir_value_operand(fn, g, ctx, map, op);
  if (v.kind != MIR_OPK_VREG) {
    fn->has_error = 1;
    return MIR_VREG_NONE;
  }
  if ((op->kind == IR_OPERAND_SYMBOL && op->name &&
       mir_name_is_indirect_param(g, irf, op->name)) ||
      (mir_operand_struct_home_size(g, irf, op) == 0 &&
       mir_temp_is_indirect_call_result(irf, op))) {
    if (!mir_emit1(fn, MIR_MOV, mir_op_vreg(base), v, mir_op_none(), 8, 0, 0)) {
      return MIR_VREG_NONE;
    }
    return base;
  }
  fn->vregs[v.vreg].address_taken = 1;
  if (fn->vregs[v.vreg].home_bytes < ((sz + 7) & ~7)) {
    fn->vregs[v.vreg].home_bytes = (sz + 7) & ~7;
  }
  if (!mir_emit1(fn, MIR_LEA_LOCAL, mir_op_vreg(base), v, mir_op_none(), 8, 0,
                 0)) {
    return MIR_VREG_NONE;
  }
  return base;
}

static MirOperand mir_address_operand(MirFunction *fn, CodeGenerator *g,
                                      BinaryFunctionContext *ctx,
                                      MirNameMap *map, const IROperand *op) {
  if (op->kind == IR_OPERAND_SYMBOL && op->name) {
    const IRFunction *irf =
        ctx && ctx->function_name
            ? code_generator_find_ir_function_binary(g, ctx->function_name)
            : NULL;
    if (mir_name_is_string_local(g, irf, op->name)) {
      MirVregId a = mir_emit_indirect_source_addr(fn, g, ctx, map, irf, op, 16);
      if (a == MIR_VREG_NONE) {
        fn->has_error = 1;
        return mir_op_none();
      }
      return mir_op_vreg(a);
    }
    if (mir_name_is_global_aggregate(g, irf, op->name)) {
      MirVregId a = mir_new_vreg(fn, MIR_RC_GP, 8);
      const CgSym *s =
          g->ir_program ? code_generator_lookup_symbol(g, op->name) : NULL;
      int is_extern = (s && s->is_extern) ? 1 : 0;
      if (a == MIR_VREG_NONE ||
          !mir_emit1(fn, MIR_LEA_GLOBAL, mir_op_vreg(a),
                     mir_op_symbol(op->name), mir_op_none(), 8, is_extern, 0)) {
        fn->has_error = 1;
        return mir_op_none();
      }
      return mir_op_vreg(a);
    }
  }
  {
    MirOperand addr = mir_value_operand(fn, g, ctx, map, op);
    if (addr.kind == MIR_OPK_IMM) {
      MirVregId t = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (t == MIR_VREG_NONE ||
          !mir_emit1(fn, MIR_MOV, mir_op_vreg(t), addr, mir_op_none(), 8, 0,
                     0)) {
        fn->has_error = 1;
        return mir_op_none();
      }
      return mir_op_vreg(t);
    }
    return addr;
  }
}

static int mir_emit_fmov(MirFunction *fn, MirOperand dst, MirOperand src,
                         int width) {
  MirInst in;
  memset(&in, 0, sizeof(in));
  in.op = MIR_MOV;
  in.is_float = 1;
  in.dst = dst;
  in.a = src;
  in.width = width;
  in.ir_index = -1;
  return mir_emit(fn, &in);
}

static MirOperand mir_float_const_operand(MirFunction *fn, double value,
                                          int width_bytes);

static MirOperand coerce_float_operand(MirFunction *fn, CodeGenerator *g,
                                       BinaryFunctionContext *ctx,
                                       MirNameMap *map, const IROperand *op,
                                       int target_bytes);

static int mir_emit_float_stack_arg(MirFunction *fn, CodeGenerator *g,
                                    BinaryFunctionContext *ctx, MirNameMap *map,
                                    const IROperand *arg_op, int pfb,
                                    int slot) {
  MirOperand fv = coerce_float_operand(fn, g, ctx, map, arg_op, pfb / 8);
  if (fv.kind == MIR_OPK_FIMM) {
    MirVregId t = mir_new_vreg(fn, MIR_RC_XMM, pfb / 8);
    if (t == MIR_VREG_NONE || !mir_emit_fmov(fn, mir_op_vreg(t), fv, pfb / 8)) {
      return 0;
    }
    fv = mir_op_vreg(t);
  }
  MirInst st;
  memset(&st, 0, sizeof(st));
  st.op = MIR_STORE_OUTARG;
  st.is_float = 1;
  st.a = fv;
  st.b = mir_op_imm(slot);
  st.width = pfb / 8;
  st.ir_index = -1;
  return mir_emit(fn, &st);
}

static uint64_t mir_float_bits_at(double value, int width_bytes) {
  if (width_bytes == 4) {
    float f = (float)value;
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
  }
  uint64_t u;
  memcpy(&u, &value, sizeof(u));
  return u;
}

static MirVregId mir_pool_lookup(MirFunction *fn, uint64_t bits, int width) {
  for (size_t i = 0; i < fn->fconst_count; i++) {
    if (fn->fconsts[i].bits == bits && fn->fconsts[i].width == width) {
      return fn->fconsts[i].vreg;
    }
  }
  return MIR_VREG_NONE;
}

static int mir_pool_add(MirFunction *fn, uint64_t bits, int width) {
  if (mir_pool_lookup(fn, bits, width) != MIR_VREG_NONE) {
    return 1;
  }
  if (fn->fconst_count >= fn->fconst_capacity) {
    size_t nc = fn->fconst_capacity ? fn->fconst_capacity * 2 : 8;
    MirFConst *grown =
        (MirFConst *)realloc(fn->fconsts, nc * sizeof(MirFConst));
    if (!grown) {
      fn->has_error = 1;
      return 0;
    }
    fn->fconsts = grown;
    fn->fconst_capacity = nc;
  }
  MirVregId v = mir_new_vreg(fn, MIR_RC_XMM, width);
  if (v == MIR_VREG_NONE) {
    return 0;
  }
  fn->fconsts[fn->fconst_count].bits = bits;
  fn->fconsts[fn->fconst_count].width = width;
  fn->fconsts[fn->fconst_count].vreg = v;
  fn->fconst_count++;
  return mir_emit_fmov(fn, mir_op_vreg(v), mir_op_fimm(bits), width);
}

static MirOperand mir_float_const_operand(MirFunction *fn, double value,
                                          int width) {
  uint64_t bits = mir_float_bits_at(value, width);
  MirVregId v = mir_pool_lookup(fn, bits, width);
  return (v != MIR_VREG_NONE) ? mir_op_vreg(v) : mir_op_fimm(bits);
}

static MirOperand coerce_float_operand(MirFunction *fn, CodeGenerator *g,
                                       BinaryFunctionContext *ctx,
                                       MirNameMap *map, const IROperand *op,
                                       int target_bytes) {
  if (op->kind == IR_OPERAND_FLOAT) {
    return mir_float_const_operand(fn, op->float_value, target_bytes);
  }
  if (op->kind == IR_OPERAND_INT) {
    return mir_float_const_operand(fn, (double)op->int_value, target_bytes);
  }
  MirOperand v = mir_value_operand(fn, g, ctx, map, op);
  int fb = code_generator_binary_operand_float_bits(g, ctx, op);
  if (fb == 0) {
    MirVregId tmp = mir_new_vreg(fn, MIR_RC_XMM, target_bytes);
    if (tmp == MIR_VREG_NONE) {
      return v;
    }
    mir_emit1(fn, MIR_CVTSI2F, mir_op_vreg(tmp), v, mir_op_none(), target_bytes,
              0, 0);
    return mir_op_vreg(tmp);
  }
  if (fb / 8 != target_bytes) {
    MirVregId tmp = mir_new_vreg(fn, MIR_RC_XMM, target_bytes);
    if (tmp == MIR_VREG_NONE) {
      return v;
    }
    mir_emit1(fn, MIR_CVTF2F, mir_op_vreg(tmp), v, mir_op_none(), target_bytes,
              0, 0);
    return mir_op_vreg(tmp);
  }
  return v;
}

static int mir_float_cmp_width(CodeGenerator *g, BinaryFunctionContext *ctx,
                               const IRInstruction *in) {
  int fb = code_generator_binary_operand_float_bits(g, ctx, &in->lhs);
  if (!fb) {
    fb = code_generator_binary_operand_float_bits(g, ctx, &in->rhs);
  }
  return fb ? fb / 8 : 8;
}

typedef struct {
  size_t *slots;
  size_t mask;
} MirIrLabelTable;

static int mir_ir_label_table_build(const IRFunction *function,
                                    MirIrLabelTable *table) {
  size_t capacity = 16;
  while (capacity < function->instruction_count * 2) {
    capacity *= 2;
  }
  table->slots = (size_t *)calloc(capacity, sizeof(size_t));
  table->mask = capacity - 1;
  if (!table->slots) {
    return 0;
  }
  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *in = &function->instructions[i];
    if (in->op != IR_OP_LABEL || !in->text) {
      continue;
    }
    size_t h = mettle_fnv1a_hash(in->text) & table->mask;
    int seen = 0;
    while (table->slots[h]) {
      const IRInstruction *other = &function->instructions[table->slots[h] - 1];
      if (strcmp(other->text, in->text) == 0) {
        seen = 1;
        break;
      }
      h = (h + 1) & table->mask;
    }
    if (!seen) {
      table->slots[h] = i + 1;
    }
  }
  return 1;
}

static size_t mir_ir_label_index(const IRFunction *function,
                                 const MirIrLabelTable *table,
                                 const char *name) {
  if (!name) {
    return SIZE_MAX;
  }
  size_t h = mettle_fnv1a_hash(name) & table->mask;
  while (table->slots[h]) {
    size_t at = table->slots[h] - 1;
    if (strcmp(function->instructions[at].text, name) == 0) {
      return at;
    }
    h = (h + 1) & table->mask;
  }
  return SIZE_MAX;
}

static int mir_build_const_pool(MirFunction *fn, CodeGenerator *g,
                                BinaryFunctionContext *ctx,
                                IRFunction *function) {
  size_t n = function->instruction_count;
  if (n == 0) {
    return 1;
  }
  char *in_loop = (char *)calloc(n, 1);
  MirIrLabelTable labels = {NULL, 0};
  if (!in_loop || !mir_ir_label_table_build(function, &labels)) {
    free(in_loop);
    free(labels.slots);
    fn->has_error = 1;
    return 0;
  }
  for (size_t j = 0; j < n; j++) {
    const IRInstruction *in = &function->instructions[j];
    const char *target = (in->op == IR_OP_JUMP || in->op == IR_OP_BRANCH_ZERO)
                             ? in->text
                             : NULL;
    if (!target) {
      continue;
    }
    size_t l = mir_ir_label_index(function, &labels, target);
    if (l != SIZE_MAX && l < j) {
      for (size_t k = l; k <= j; k++) {
        in_loop[k] = 1;
      }
    }
  }
  free(labels.slots);

  int ok = 1;
  for (size_t j = 0; j < n && ok; j++) {
    if (!in_loop[j]) {
      continue;
    }
    const IRInstruction *in = &function->instructions[j];
    if (in->op == IR_OP_BINARY && !in->is_float && in->text &&
        (in->text[0] == '/' || in->text[0] == '%') && in->text[1] == '\0' &&
        in->rhs.kind == IR_OPERAND_INT) {
      int uns = in->is_unsigned || mir_operand_is_unsigned(g, ctx, &in->lhs);
      int64_t M;
      if (mir_divmod_magic(in->rhs.int_value, uns, &M) && !mir_iconst_add(fn, M)) {
        ok = 0;
        break;
      }
    }
    const IROperand *ops[2] = {NULL, NULL};
    int w = 0;
    if (in->op == IR_OP_BINARY && in->is_float) {
      int fb = code_generator_binary_instruction_result_float_bits(g, ctx, in);
      w = fb ? fb / 8 : 8;
      ops[0] = &in->lhs;
      ops[1] = &in->rhs;
    } else if (in->op == IR_OP_ASSIGN) {
      int fb = code_generator_binary_operand_float_bits(g, ctx, &in->dest);
      if (fb) {
        w = fb / 8;
        ops[0] = &in->lhs;
      }
    }
    if (!w) {
      continue;
    }
    for (int k = 0; k < 2; k++) {
      if (ops[k] && ops[k]->kind == IR_OPERAND_FLOAT) {
        if (!mir_pool_add(fn, mir_float_bits_at(ops[k]->float_value, w), w)) {
          ok = 0;
          break;
        }
      }
    }
  }
  free(in_loop);
  return ok;
}

struct MirTempUseIndex;

static int mir_temp_def_census(const struct MirTempUseIndex *ix,
                               const char *name, int *defs_out,
                               long *first_def_out);

static int mir_fused_cmp_imm(CodeGenerator *g, BinaryFunctionContext *ctx,
                             const IRFunction *f, const IROperand *op,
                             long long *out,
                             const struct MirTempUseIndex *uses) {
  long long v;
  if (op->kind == IR_OPERAND_INT) {
    v = op->int_value;
  } else if (op->kind == IR_OPERAND_TEMP && op->name) {
    const IRInstruction *def = NULL;
    int defs = 0;
    long first_def = -1;
    if (uses) {
      if (mir_temp_def_census(uses, op->name, &defs, &first_def) &&
          first_def >= 0) {
        def = &f->instructions[first_def];
      }
    } else {
      for (size_t i = 0; i < f->instruction_count; i++) {
        const IRInstruction *in = &f->instructions[i];
        if (ir_operand_is_temp(&in->dest) &&
            strcmp(in->dest.name, op->name) == 0) {
          def = in;
          defs++;
        }
      }
    }
    if (defs != 1 || !def || def->op != IR_OP_CAST ||
        def->lhs.kind != IR_OPERAND_INT || !def->text) {
      return 0;
    }
    const MtlcType *dt = code_generator_binary_get_resolved_type(g, def->text, 0);
    if (!dt || code_generator_binary_resolved_type_float_bits(dt)) {
      return 0;
    }
    (void)ctx;
    int sz = code_generator_binary_resolved_type_scalar_size(dt);
    int sgn = code_generator_binary_resolved_type_is_signed_integer(dt);
    v = def->lhs.int_value;
    if (sz == 1) {
      v = sgn ? (long long)(signed char)v : (long long)(unsigned char)v;
    } else if (sz == 2) {
      v = sgn ? (long long)(short)v : (long long)(unsigned short)v;
    } else if (sz == 4) {
      v = sgn ? (long long)(int)v : (long long)(unsigned int)v;
    } else if (sz != 8) {
      return 0;
    }
  } else {
    return 0;
  }
  if (v < -2147483648LL || v > 2147483647LL) {
    return 0;
  }
  *out = v;
  return 1;
}

static int mir_lower_compare_branch(MirFunction *fn, CodeGenerator *g,
                                    BinaryFunctionContext *ctx, MirNameMap *map,
                                    const IRFunction *ir_function,
                                    const IRInstruction *cmp,
                                    const IRInstruction *br) {
  if (cmp->is_float) {
    int swap;
    unsigned char cc = 0;
    if (!mir_float_cmp_info(cmp->text, 1, &swap, &cc)) {
      fn->has_error = 1;
      return 0;
    }
    int w = mir_float_cmp_width(g, ctx, cmp);
    const IROperand *lo = swap ? &cmp->rhs : &cmp->lhs;
    const IROperand *ro = swap ? &cmp->lhs : &cmp->rhs;
    MirOperand a = coerce_float_operand(fn, g, ctx, map, lo, w);
    MirOperand b = coerce_float_operand(fn, g, ctx, map, ro, w);
    return mir_emit1(fn, MIR_FCMPBR, mir_op_label(br->text), a, b, w, 0, cc);
  }
  MirOperand a = mir_value_operand(fn, g, ctx, map, &cmp->lhs);
  int uns = cmp->is_unsigned || mir_operand_is_unsigned(g, ctx, &cmp->lhs) ||
            mir_operand_is_unsigned(g, ctx, &cmp->rhs);
  long long imm;
  MirOperand b;
  if (mir_fused_cmp_imm(g, ctx, ir_function, &cmp->rhs, &imm,
                        fn->temp_uses)) {
    b = mir_op_imm(imm);
  } else {
    b = mir_value_operand(fn, g, ctx, map, &cmp->rhs);
  }
  unsigned char cc = 0;
  if (!mir_false_jcc(cmp->text, uns, &cc)) {
    fn->has_error = 1;
    return 0;
  }
  int w = mir_int_compare_width(g, ctx, cmp->text, &cmp->lhs, &cmp->rhs);
  return mir_emit1(fn, MIR_CMPBR, mir_op_label(br->text), a, b, w, uns, cc);
}

struct MirTempUseIndex;

static int mir_temp_read_count(const struct MirTempUseIndex *ix,
                               const char *name);

static int mir_operand_is_temp(const IROperand *operand, const char *name) {
  return operand->kind == IR_OPERAND_TEMP && operand->name &&
         operand->name[0] == name[0] && strcmp(operand->name, name) == 0;
}

static long mir_select_condition_compare(const IRFunction *f,
                                         const struct MirTempUseIndex *uses,
                                         const IRInstruction *sel);

static int mir_temp_use_count(const IRFunction *function, const char *name) {
  int count = 0;

  for (size_t i = 0; i < function->instruction_count; i++) {
    const IRInstruction *in = &function->instructions[i];
    count += mir_operand_is_temp(&in->lhs, name);
    count += mir_operand_is_temp(&in->rhs, name);
    if (in->op == IR_OP_STORE) {
      count += mir_operand_is_temp(&in->dest, name);
    }
    for (size_t a = 0; a < in->argument_count; a++) {
      count += mir_operand_is_temp(&in->arguments[a], name);
    }
  }
  return count;
}

static int mir_fuses_compare_branch(CodeGenerator *g, IRFunction *function,
                                    size_t i,
                                    const struct MirTempUseIndex *uses) {
  if (i + 1 >= function->instruction_count) {
    return 0;
  }
  const IRInstruction *cmp = &function->instructions[i];
  const IRInstruction *br = &function->instructions[i + 1];
  if (cmp->op != IR_OP_BINARY || !cmp->text ||
      cmp->dest.kind != IR_OPERAND_TEMP || !cmp->dest.name) {
    return 0;
  }
  int sw;
  unsigned char fcc;
  int ok_cmp = cmp->is_float ? mir_float_cmp_info(cmp->text, 1, &sw, &fcc)
                             : mir_is_comparison(cmp->text);
  if (!ok_cmp) {
    return 0;
  }
  if (br->op != IR_OP_BRANCH_ZERO || br->lhs.kind != IR_OPERAND_TEMP ||
      !br->lhs.name || strcmp(br->lhs.name, cmp->dest.name) != 0) {
    return 0;
  }
  (void)g;
  if (uses) {
    return mir_temp_read_count(uses, cmp->dest.name) == 1;
  }
  return mir_temp_use_count(function, cmp->dest.name) == 1;
}

static int mir_lower_ir_kernel(MirFunction *fn, CodeGenerator *g,
                               BinaryFunctionContext *ctx, MirNameMap *map,
                               const IRInstruction *in) {
  int kernel_index = mir_ir_kernel_index_for_op(in->op);
  if (kernel_index < 0) {
    fn->has_error = 1;
    return 0;
  }

  if (in->op == IR_OP_MEMCPY_INLINE && in->rhs.kind == IR_OPERAND_INT &&
      in->rhs.int_value > 0 && in->rhs.int_value <= MIR_STRUCT_COPY_UNROLL_MAX) {
    MirOperand to = mir_value_operand(fn, g, ctx, map, &in->dest);
    MirOperand from = mir_value_operand(fn, g, ctx, map, &in->lhs);
    if (to.kind == MIR_OPK_VREG && from.kind == MIR_OPK_VREG) {
      return mir_emit_struct_copy(fn, to.vreg, from.vreg,
                                  (int)in->rhs.int_value);
    }
  }

  MirKernelAux *aux = (MirKernelAux *)calloc(1, sizeof(MirKernelAux));
  if (!mir_function_own_aux(fn, aux)) {
    return 0;
  }
  aux->ir = in;
  aux->kernel_index = kernel_index;

  MirVregId source[MIR_KERNEL_MAX_SLOTS];
  int is_float[MIR_KERNEL_MAX_SLOTS];
  int width[MIR_KERNEL_MAX_SLOTS];

  for (int k = 0;; k++) {
    const IROperand *op = mir_instruction_operand_at(in, k);
    if (!op) {
      break;
    }
    if (op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) {
      continue;
    }
    MirOperand v = mir_value_operand(fn, g, ctx, map, op);
    if (v.kind != MIR_OPK_VREG) {
      fn->has_error = 1;
      return 0;
    }
    int slot = -1;
    for (int s = 0; s < aux->slot_count; s++) {
      if (source[s] == v.vreg) {
        slot = s;
        break;
      }
    }
    if (slot < 0) {
      if (aux->slot_count >= MIR_KERNEL_MAX_SLOTS) {
        fn->has_error = 1;
        return 0;
      }
      int fb = code_generator_binary_operand_float_bits(g, ctx, op);
      slot = aux->slot_count++;
      source[slot] = v.vreg;
      is_float[slot] = fb ? 1 : 0;
      width[slot] = fb ? fb / 8 : 8;
      MirVregId stage = mir_new_vreg(fn, fb ? MIR_RC_XMM : MIR_RC_GP,
                                     width[slot]);
      if (stage == MIR_VREG_NONE) {
        return 0;
      }
      fn->vregs[stage].address_taken = 1;
      aux->slot_vreg[slot] = stage;
    }
    if (aux->operand_count >= MIR_KERNEL_MAX_SLOTS) {
      fn->has_error = 1;
      return 0;
    }
    aux->operand[aux->operand_count] = op;
    aux->operand_slot[aux->operand_count] = slot;
    aux->operand_count++;
  }

  for (int s = 0; s < aux->slot_count; s++) {
    MirOperand stage = mir_op_vreg(aux->slot_vreg[s]);
    MirOperand src = mir_op_vreg(source[s]);
    if (is_float[s] ? !mir_emit_fmov(fn, stage, src, width[s])
                    : !mir_emit1(fn, MIR_MOV, stage, src, mir_op_none(), 8, 0,
                                 0)) {
      return 0;
    }
  }

  {
    MirInst kin;
    memset(&kin, 0, sizeof(kin));
    kin.op = MIR_IR_KERNEL;
    kin.dst = mir_op_imm(kernel_index);
    kin.ir_index = -1;
    kin.aux = aux;
    if (!mir_emit(fn, &kin)) {
      return 0;
    }
  }

  for (int s = 0; s < aux->slot_count; s++) {
    MirOperand stage = mir_op_vreg(aux->slot_vreg[s]);
    MirOperand dst = mir_op_vreg(source[s]);
    if (is_float[s] ? !mir_emit_fmov(fn, dst, stage, width[s])
                    : !mir_emit1(fn, MIR_MOV, dst, stage, mir_op_none(), 8, 0,
                                 0)) {
      return 0;
    }
  }
  return 1;
}

static int mir_return_literal_is_canonical(const MirFunction *fn,
                                          const IROperand *value) {
  long long v;
  int bits;
  if (!value || value->kind != IR_OPERAND_INT) {
    return 0;
  }
  v = value->int_value;
  bits = fn->scalar_return_width * 8;
  if (fn->scalar_return_signed) {
    return v >= -(1ll << (bits - 1)) && v < (1ll << (bits - 1));
  }
  return v >= 0 && v < (1ll << bits);
}

static int mir_home_volatile_local(MirFunction *fn, CodeGenerator *g,
                                   BinaryFunctionContext *ctx, MirNameMap *map,
                                   const IRInstruction *in) {
  if (!in->is_volatile || in->dest.kind != IR_OPERAND_SYMBOL) {
    return 1;
  }
  MirOperand v = mir_value_operand(fn, g, ctx, map, &in->dest);
  if (v.kind != MIR_OPK_VREG) {
    return 1;
  }
  int size = in->value_type ? (int)code_generator_abi_type_size(in->value_type) : 8;
  fn->vregs[v.vreg].address_taken = 1;
  if (fn->vregs[v.vreg].home_bytes < (size < 8 ? 8 : size)) {
    fn->vregs[v.vreg].home_bytes = size < 8 ? 8 : size;
  }
  return 1;
}

static int mir_lower_control(MirFunction *fn, CodeGenerator *g,
                        BinaryFunctionContext *ctx, MirNameMap *map,
                        const IRInstruction *in,
                        const MirGlobalWriteback *wb, int *handled) {
  (void)g;
  (void)ctx;
  (void)map;
  (void)wb;
  *handled = 1;
  switch (in->op) {
  case IR_OP_NOP:
    return 1;
  case IR_OP_DECLARE_LOCAL:
    return mir_home_volatile_local(fn, g, ctx, map, in);

  case IR_OP_LABEL:
    return mir_emit1(fn, MIR_LABEL, mir_op_label(in->text), mir_op_none(),
                     mir_op_none(), 8, 0, 0);

  case IR_OP_JUMP:
    return mir_emit1(fn, MIR_JMP, mir_op_label(in->text), mir_op_none(),
                     mir_op_none(), 8, 0, 0);

  case IR_OP_INLINE_ASM: {
    MirAsmAux *aux = (MirAsmAux *)calloc(1, sizeof(MirAsmAux));
    const char *cursor = in->text;
    char name[128];
    MirInst asm_inst;
    if (!aux) {
      fn->has_error = 1;
      return 0;
    }
    aux->ir = in;
    while (mir_asm_next_binding(&cursor, name, sizeof(name))) {
      const MtlcType *type = mir_local_or_param_type(g, fn->ir_function, name, NULL);
      int seen = 0;
      MirVregId v;
      int bytes;
      if (!type) {
        continue;
      }
      for (int k = 0; k < aux->count; k++) {
        if (strcmp(aux->names[k], name) == 0) {
          seen = 1;
          break;
        }
      }
      if (seen) {
        continue;
      }
      if (aux->count >= MIR_ASM_MAX_BINDS) {
        free(aux);
        fn->has_error = 1;
        return 0;
      }
      {
        IROperand probe;
        char *owned = mir_function_own_aux(fn, mettle_strdup(name));
        if (!owned) {
          free(aux);
          return 0;
        }
        memset(&probe, 0, sizeof(probe));
        probe.kind = IR_OPERAND_SYMBOL;
        probe.name = owned;
        MirOperand value = mir_value_operand(fn, g, ctx, map, &probe);
        if (value.kind != MIR_OPK_VREG) {
          free(aux);
          fn->has_error = 1;
          return 0;
        }
        v = value.vreg;
        aux->names[aux->count] = owned;
      }
      bytes = (int)((code_generator_abi_type_size(type) + 7) & ~(size_t)7);
      fn->vregs[v].address_taken = 1;
      if (fn->vregs[v].home_bytes < bytes) {
        fn->vregs[v].home_bytes = bytes;
      }
      aux->vregs[aux->count] = v;
      aux->count++;
    }
    if (!mir_function_own_aux(fn, aux)) {
      return 0;
    }
    memset(&asm_inst, 0, sizeof(asm_inst));
    asm_inst.op = MIR_INLINE_ASM;
    asm_inst.dst = mir_op_none();
    asm_inst.a = mir_op_none();
    asm_inst.b = mir_op_none();
    asm_inst.width = 8;
    asm_inst.ir_index = -1;
    asm_inst.aux = aux;
    return mir_emit(fn, &asm_inst);
  }

  case IR_OP_BRANCH_ZERO: {
    int cfb = code_generator_binary_operand_float_bits(g, ctx, &in->lhs);
    if (cfb) {
      int cw = cfb / 8;
      MirOperand fv = coerce_float_operand(fn, g, ctx, map, &in->lhs, cw);
      MirOperand fz = mir_float_const_operand(fn, 0.0, cw);
      MirVregId eq = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (eq == MIR_VREG_NONE ||
          !mir_emit1(fn, MIR_FSETCC, mir_op_vreg(eq), fv, fz, cw, 0, 0x94)) {
        return 0;
      }
      return mir_emit1(fn, MIR_JCC, mir_op_label(in->text), mir_op_vreg(eq),
                       mir_op_none(), 8, 0, 0x85);
    }
    if (in->lhs.kind == IR_OPERAND_INT) {
      if (in->lhs.int_value != 0) {
        return 1;
      }
      return mir_emit1(fn, MIR_JMP, mir_op_label(in->text), mir_op_none(),
                       mir_op_none(), 8, 0, 0);
    }
    MirOperand cond = mir_value_operand(fn, g, ctx, map, &in->lhs);
    return mir_emit1(fn, MIR_JCC, mir_op_label(in->text), cond, mir_op_none(), 8,
                     0, 0x84 );
  }

  case IR_OP_BRANCH_EQ: {
    MirOperand a = mir_value_operand(fn, g, ctx, map, &in->lhs);
    MirOperand b = mir_value_operand(fn, g, ctx, map, &in->rhs);
    return mir_emit1(fn, MIR_CMPBR, mir_op_label(in->text), a, b, 8, 0,
                     0x84 );
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int mir_lower_assign(MirFunction *fn, CodeGenerator *g,
                        BinaryFunctionContext *ctx, MirNameMap *map,
                        const IRInstruction *in,
                        const MirGlobalWriteback *wb, int *handled) {
  (void)g;
  (void)ctx;
  (void)map;
  (void)wb;
  *handled = 1;
  switch (in->op) {
  case IR_OP_ASSIGN: {
    {
      const IRFunction *airf =
          ctx && ctx->function_name
              ? code_generator_find_ir_function_binary(g, ctx->function_name)
              : NULL;
      int ssz = mir_operand_struct_home_size(g, airf, &in->dest);
      if (ir_operand_is_symbol(&in->dest) &&
          mir_name_is_global_aggregate(g, airf, in->dest.name)) {
        const CgSym *gs = code_generator_lookup_symbol(g, in->dest.name);
        int gsz = gs && gs->type ? (int)code_generator_abi_type_size(gs->type)
                                 : 0;
        int is_extern = (gs && gs->is_extern) ? 1 : 0;
        MirVregId sb;
        MirVregId db = mir_new_vreg(fn, MIR_RC_GP, 8);
        if (gsz <= 0 || db == MIR_VREG_NONE) {
          fn->has_error = 1;
          return 0;
        }
        sb = mir_emit_indirect_source_addr(fn, g, ctx, map, airf, &in->lhs,
                                           gsz);
        if (sb == MIR_VREG_NONE ||
            !mir_emit1(fn, MIR_LEA_GLOBAL, mir_op_vreg(db),
                       mir_op_symbol(in->dest.name), mir_op_none(), 8,
                       is_extern, 0) ||
            !mir_emit_struct_copy(fn, db, sb, gsz)) {
          return 0;
        }
        return 1;
      }
      if (ir_operand_is_symbol(&in->dest) &&
          mir_name_is_indirect_param(g, airf, in->dest.name)) {
        const MtlcType *pt =
            mir_local_or_param_type(g, airf, in->dest.name, NULL);
        int psz = pt ? (int)code_generator_abi_type_size(pt) : 0;
        MirOperand pointer = mir_value_operand(fn, g, ctx, map, &in->dest);
        MirVregId sb;
        if (psz <= 0 || pointer.kind != MIR_OPK_VREG) {
          fn->has_error = 1;
          return 0;
        }
        sb = mir_emit_indirect_source_addr(fn, g, ctx, map, airf, &in->lhs, psz);
        if (sb == MIR_VREG_NONE ||
            !mir_emit_struct_copy(fn, pointer.vreg, sb, psz)) {
          return 0;
        }
        return 1;
      }
      if (ssz > 0) {
        MirOperand dsym = mir_value_operand(fn, g, ctx, map, &in->dest);
        if (dsym.kind != MIR_OPK_VREG) {
          fn->has_error = 1;
          return 0;
        }
        fn->vregs[dsym.vreg].address_taken = 1;
        if (fn->vregs[dsym.vreg].home_bytes < ssz) {
          fn->vregs[dsym.vreg].home_bytes = ssz;
        }
        MirVregId sb = mir_emit_indirect_source_addr(fn, g, ctx, map, airf,
                                                     &in->lhs, ssz);
        MirVregId db = mir_new_vreg(fn, MIR_RC_GP, 8);
        if (sb == MIR_VREG_NONE || db == MIR_VREG_NONE ||
            !mir_emit1(fn, MIR_LEA_LOCAL, mir_op_vreg(db), dsym, mir_op_none(), 8,
                       0, 0) ||
            !mir_emit_struct_copy(fn, db, sb, ssz)) {
          return 0;
        }
        return 1;
      }
    }
    MirOperand dst = mir_value_operand(fn, g, ctx, map, &in->dest);
    int dfb = code_generator_binary_operand_float_bits(g, ctx, &in->dest);
    if (dfb) {
      int sfb = code_generator_binary_operand_float_bits(g, ctx, &in->lhs);
      if (in->lhs.kind == IR_OPERAND_FLOAT) {
        MirOperand lit = mir_float_const_operand(fn, in->lhs.float_value, dfb / 8);
        return mir_emit_fmov(fn, dst, lit, dfb / 8);
      }
      if (in->lhs.kind == IR_OPERAND_INT) {
        MirOperand lit =
            mir_float_const_operand(fn, (double)in->lhs.int_value, dfb / 8);
        return mir_emit_fmov(fn, dst, lit, dfb / 8);
      }
      MirOperand src = mir_value_operand(fn, g, ctx, map, &in->lhs);
      if (sfb && sfb != dfb) {
        return mir_emit1(fn, MIR_CVTF2F, dst, src, mir_op_none(), dfb / 8, 0, 0);
      }
      return mir_emit_fmov(fn, dst, src, dfb / 8);
    }
    if (in->lhs.kind == IR_OPERAND_STRING) {
      const char *lit = in->lhs.name ? in->lhs.name : "";
      return mir_emit1(fn, MIR_LEA_CSTR, dst, mir_op_symbol(lit),
                       mir_op_none(), 8, 0, 0);
    }
    MirOperand src = mir_value_operand(fn, g, ctx, map, &in->lhs);
    return mir_emit1(fn, MIR_MOV, dst, src, mir_op_none(), 8, 0, 0);
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int mir_lower_float_binary(MirFunction *fn, CodeGenerator *g,
                                  BinaryFunctionContext *ctx,
                                  MirNameMap *map,
                                  const IRInstruction *in,
                                  MirOperand dst) {
    MirOpcode fop = MIR_FADD;
    if (mir_float_arith_opcode(in->text, &fop)) {
      int fb = code_generator_binary_instruction_result_float_bits(g, ctx, in);
      int w = fb ? fb / 8 : 8;
      MirOperand fa = coerce_float_operand(fn, g, ctx, map, &in->lhs, w);
      MirOperand fbop = coerce_float_operand(fn, g, ctx, map, &in->rhs, w);
      return mir_emit1(fn, fop, dst, fa, fbop, w, 0, 0);
    }
    int swap;
    unsigned char cc = 0;
    if (!mir_float_cmp_info(in->text, 0, &swap, &cc)) {
      fn->has_error = 1;
      return 0;
    }
    int w = mir_float_cmp_width(g, ctx, in);
    const IROperand *lo = swap ? &in->rhs : &in->lhs;
    const IROperand *ro = swap ? &in->lhs : &in->rhs;
    MirOperand fa = coerce_float_operand(fn, g, ctx, map, lo, w);
    MirOperand fbop = coerce_float_operand(fn, g, ctx, map, ro, w);
    return mir_emit1(fn, MIR_FSETCC, dst, fa, fbop, w, 0, cc);
}

static int mir_divmod_operand_is_stable(CodeGenerator *g, const IRFunction *irf,
                                        const IROperand *op) {
  if (op->kind == IR_OPERAND_INT || op->kind == IR_OPERAND_TEMP) {
    return 1;
  }
  if (op->kind != IR_OPERAND_SYMBOL || !op->name ||
      mir_name_is_global_variable(g, op->name)) {
    return 0;
  }
  for (size_t i = 0; i < irf->instruction_count; i++) {
    const IRInstruction *other = &irf->instructions[i];
    if (other->op == IR_OP_INLINE_ASM ||
        (other->op == IR_OP_ADDRESS_OF &&
         mir_ir_operand_equal(&other->lhs, op))) {
      return 0;
    }
  }
  return 1;
}

static const IRInstruction *mir_find_divmod_sibling(
    MirFunction *fn, CodeGenerator *g, BinaryFunctionContext *ctx,
    const IRInstruction *in, unsigned char mod) {
  const IRFunction *irf =
      ctx && ctx->function_name
          ? code_generator_find_ir_function_binary(g, ctx->function_name)
          : NULL;
  const IRInstruction *sibling = NULL;
  if (irf && in >= irf->instructions &&
      in < irf->instructions + irf->instruction_count &&
      fn->divmod_precomp_count < 16 &&
      (in->dest.kind == IR_OPERAND_TEMP ||
       in->dest.kind == IR_OPERAND_SYMBOL) &&
      !mir_ir_operand_equal(&in->dest, &in->lhs) &&
      !mir_ir_operand_equal(&in->dest, &in->rhs) &&
      mir_divmod_operand_is_stable(g, irf, &in->lhs) &&
      mir_divmod_operand_is_stable(g, irf, &in->rhs)) {
    size_t idx = (size_t)(in - irf->instructions);
    for (size_t j = idx + 1; j < irf->instruction_count; j++) {
      const IRInstruction *nx = &irf->instructions[j];
      if (nx->op == IR_OP_LABEL || nx->op == IR_OP_JUMP ||
          nx->op == IR_OP_BRANCH_ZERO || nx->op == IR_OP_BRANCH_EQ ||
          nx->op == IR_OP_CALL || nx->op == IR_OP_RETURN) {
        break;
      }
      if (mir_ir_operand_equal(&nx->dest, &in->lhs) ||
          mir_ir_operand_equal(&nx->dest, &in->rhs)) {
        break;
      }
      if (nx->op == IR_OP_BINARY && nx->text && !nx->is_float &&
          (nx->dest.kind == IR_OPERAND_TEMP ||
           nx->dest.kind == IR_OPERAND_SYMBOL) &&
          nx->is_unsigned == in->is_unsigned &&
          ((mod && strcmp(nx->text, "/") == 0) ||
           (!mod && strcmp(nx->text, "%") == 0)) &&
          mir_ir_operand_equal(&nx->lhs, &in->lhs) &&
          mir_ir_operand_equal(&nx->rhs, &in->rhs)) {
        sibling = nx;
        break;
      }
    }
  }
  return sibling;
}

static int mir_lower_divide(MirFunction *fn, CodeGenerator *g,
                            BinaryFunctionContext *ctx,
                            MirNameMap *map,
                            const IRInstruction *in, MirOperand dst,
                            MirOperand a, MirOperand b) {
  (void)map;
    int uns = in->is_unsigned || mir_operand_is_unsigned(g, ctx, &in->lhs);
    unsigned char mod = (in->text[0] == '%') ? 1 : 0;

    if (in->rhs.kind == IR_OPERAND_INT &&
        mir_emit_const_divmod(fn, dst, a, in->rhs.int_value, uns, mod)) {
      return 1;
    }

    for (size_t k = 0; k < fn->divmod_precomp_count; k++) {
      if (fn->divmod_precomp[k].sibling == in) {
        return mir_emit1(fn, MIR_MOV, dst,
                         mir_op_vreg(fn->divmod_precomp[k].vreg),
                         mir_op_none(), 8, 0, 0);
      }
    }

    const IRInstruction *sibling =
        mir_find_divmod_sibling(fn, g, ctx, in, mod);

    if (sibling) {
      MirVregId qv = mir_new_vreg(fn, MIR_RC_GP, 8);
      MirVregId rv = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (qv == MIR_VREG_NONE || rv == MIR_VREG_NONE) {
        return 0;
      }
      if (!mir_emit1(fn, MIR_IDIV, mir_op_vreg(qv), a, b, 8, uns, 0) ||
          !mir_emit1(fn, MIR_MOV, mir_op_vreg(rv),
                     mir_op_phys(BINARY_GP_RDX, MIR_RC_GP), mir_op_none(), 8, 0,
                     0)) {
        return 0;
      }
      MirVregId mine = mod ? rv : qv;
      MirVregId theirs = mod ? qv : rv;
      fn->divmod_precomp[fn->divmod_precomp_count].sibling = sibling;
      fn->divmod_precomp[fn->divmod_precomp_count].vreg = theirs;
      fn->divmod_precomp_count++;
      return mir_emit1(fn, MIR_MOV, dst, mir_op_vreg(mine), mir_op_none(), 8, 0,
                       0);
    }

    return mir_emit1(fn, MIR_IDIV, dst, a, b, 8, uns, mod);
}

static int mir_lower_binary(MirFunction *fn, CodeGenerator *g,
                        BinaryFunctionContext *ctx, MirNameMap *map,
                        const IRInstruction *in,
                        const MirGlobalWriteback *wb, int *handled) {
  (void)g;
  (void)ctx;
  (void)map;
  (void)wb;
  *handled = 1;
  switch (in->op) {
  case IR_OP_BINARY: {
    MirOperand dst = mir_value_operand(fn, g, ctx, map, &in->dest);
    MirOperand a = mir_value_operand(fn, g, ctx, map, &in->lhs);
    MirOperand b = mir_value_operand(fn, g, ctx, map, &in->rhs);
    if (in->is_float) {
      return mir_lower_float_binary(fn, g, ctx, map, in, dst);
    }
    if (mir_is_comparison(in->text)) {
      int uns = in->is_unsigned || mir_operand_is_unsigned(g, ctx, &in->lhs) ||
                mir_operand_is_unsigned(g, ctx, &in->rhs);
      unsigned char cc = 0;
      mir_setcc_opcode(in->text, uns, &cc);
      int w = mir_int_compare_width(g, ctx, in->text, &in->lhs, &in->rhs);
      return mir_emit1(fn, MIR_SETCC, dst, a, b, w, uns, cc);
    }
    if (strcmp(in->text, "/") == 0 || strcmp(in->text, "%") == 0) {
      return mir_lower_divide(fn, g, ctx, map, in, dst, a, b);
    }
    MirOpcode op = MIR_ADD;
    mir_arith_opcode(in->text, &op);
    if (op == MIR_SUB && in->lhs.kind == IR_OPERAND_INT &&
        in->lhs.int_value == 0) {
      return mir_emit1(fn, MIR_NEG, dst, b, mir_op_none(), 8, 0, 0);
    }
    int uns = 0;
    if (op == MIR_SHR) {
      if (!in->is_unsigned && !mir_operand_is_unsigned(g, ctx, &in->lhs)) {
        op = MIR_SAR;
      } else {
        uns = 1;
      }
    }
    return mir_emit1(fn, op, dst, a, b, 8, uns, 0);
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int mir_lower_fma(MirFunction *fn, CodeGenerator *g,
                         BinaryFunctionContext *ctx, MirNameMap *map,
                         const IRInstruction *in, MirOperand dst, int w) {
  MirOperand x = coerce_float_operand(fn, g, ctx, map, &in->lhs, w);
  MirOperand y = coerce_float_operand(fn, g, ctx, map, &in->rhs, w);
  MirOperand z = coerce_float_operand(fn, g, ctx, map, &in->arguments[0], w);
  MirVregId acc = mir_new_vreg(fn, MIR_RC_XMM, w);
  if (acc == MIR_VREG_NONE) {
    return 0;
  }
  if (x.kind == MIR_OPK_FIMM && y.kind == MIR_OPK_FIMM) {
    MirVregId factor = mir_new_vreg(fn, MIR_RC_XMM, w);
    if (factor == MIR_VREG_NONE ||
        !mir_emit_fmov(fn, mir_op_vreg(factor), y, w)) {
      return 0;
    }
    y = mir_op_vreg(factor);
  }
  return mir_emit_fmov(fn, mir_op_vreg(acc), z, w) &&
         mir_emit1(fn, MIR_FMA, mir_op_vreg(acc), x, y, w, 0, 0) &&
         mir_emit_fmov(fn, dst, mir_op_vreg(acc), w);
}

static int mir_lower_unary(MirFunction *fn, CodeGenerator *g,
                        BinaryFunctionContext *ctx, MirNameMap *map,
                        const IRInstruction *in,
                        const MirGlobalWriteback *wb, int *handled) {
  (void)g;
  (void)ctx;
  (void)map;
  (void)wb;
  *handled = 1;
  switch (in->op) {
  case IR_OP_UNARY: {
    MirOperand dst = mir_value_operand(fn, g, ctx, map, &in->dest);
    const char *op = in->text ? in->text : "";
    if (strcmp(op, "f32bits") == 0 || strcmp(op, "f64bits") == 0) {
      int w = op[1] == '3' ? 4 : 8;
      MirOperand x = coerce_float_operand(fn, g, ctx, map, &in->lhs, w);
      return mir_emit1(fn, MIR_MOVD_TO_GP, dst, x, mir_op_none(), w, 0, 0);
    }
    if (in->is_float && strcmp(op, "bitsf") == 0) {
      int w = in->float_bits == 32 ? 4 : 8;
      MirOperand a = mir_value_operand(fn, g, ctx, map, &in->lhs);
      return mir_emit1(fn, MIR_MOVD_TO_XMM, dst, a, mir_op_none(), w, 0, 0);
    }
    if (in->is_float) {
      int fb = code_generator_binary_instruction_result_float_bits(g, ctx, in);
      int w = fb ? fb / 8 : 8;
      if (strcmp(op, "fma") == 0) {
        return mir_lower_fma(fn, g, ctx, map, in, dst, w);
      }
      MirOperand x = coerce_float_operand(fn, g, ctx, map, &in->lhs, w);
      if (strcmp(op, "+") == 0) {
        return mir_emit_fmov(fn, dst, x, w);
      }
      if (strcmp(op, "sqrt") == 0) {
        return mir_emit1(fn, MIR_FSQRT, dst, x, mir_op_none(), w, 0, 0);
      }
      MirOperand mask = mir_op_fimm(binary_semantics_float_sign_mask(w * 8));
      return mir_emit1(fn, MIR_FXOR, dst, mask, x, w, 0, 0);
    }
    MirOperand a = mir_value_operand(fn, g, ctx, map, &in->lhs);
    if (strcmp(op, "-") == 0) {
      return mir_emit1(fn, MIR_NEG, dst, a, mir_op_none(), 8, 0, 0);
    }
    if (strcmp(op, "~") == 0) {
      return mir_emit1(fn, MIR_NOT, dst, a, mir_op_none(), 8, 0, 0);
    }
    if (strcmp(op, "+") == 0) {
      return mir_emit1(fn, MIR_MOV, dst, a, mir_op_none(), 8, 0, 0);
    }
    if (strcmp(op, "!") == 0) {
      unsigned char cc = 0;
      mir_setcc_opcode("==", 0, &cc);
      return mir_emit1(fn, MIR_SETCC, dst, a, mir_op_imm(0), 8, 0, cc);
    }
    if (strcmp(op, "popcnt") == 0) {
      return mir_emit1(fn, MIR_POPCNT, dst, a, mir_op_none(), 4, 0, 0);
    }
    if (strcmp(op, "popcnt64") == 0) {
      return mir_emit1(fn, MIR_POPCNT, dst, a, mir_op_none(), 8, 0, 0);
    }
    fn->has_error = 1;
    return 0;
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int mir_lower_cast_across_banks(MirFunction *fn, CodeGenerator *g,
                                       BinaryFunctionContext *ctx,
                                       const IRInstruction *in,
                                       MirOperand dst, MirOperand a,
                                       int *crossed) {
  *crossed = 1;
  int dfb = code_generator_binary_operand_float_bits(g, ctx, &in->dest);
  int sfb = code_generator_binary_operand_float_bits(g, ctx, &in->lhs);
  if (dfb && !sfb) {
    return mir_emit1(fn, MIR_CVTSI2F, dst, a, mir_op_none(), dfb / 8,
                     in->is_unsigned ? 1 : 0, 0);
  }
  if (!dfb && sfb) {
    const MtlcType *tt = (in->text && g->ir_program)
                   ? code_generator_named_type(g, in->text)
                   : NULL;
    int to_u64 = tt && tt->kind == MTLC_TYPE_UINT64;
    return mir_emit1(fn, MIR_CVTF2SI, dst, a, mir_op_none(), sfb / 8,
                     to_u64 ? 1 : 0, 0);
  }
  if (dfb && sfb) {
    const MtlcType *dt = NULL;
    if (in->text && g && g->ir_program) {
      dt = code_generator_named_type(g, in->text);
    }
    int is_f16 = (dt && dt->kind == MTLC_TYPE_FLOAT16) || (in->text && strcmp(in->text, "float16") == 0);
    int is_bf16 = (dt && dt->kind == MTLC_TYPE_BFLOAT16) || (in->text && strcmp(in->text, "bfloat16") == 0);
    if (is_f16 || is_bf16) {
      MirVregId xsrc = mir_new_vreg(fn, MIR_RC_XMM, 4);
      if (xsrc == MIR_VREG_NONE) {
        fn->has_error = 1;
        return 0;
      }
      if (sfb == 64) {
        if (!mir_emit1(fn, MIR_CVTF2F, mir_op_vreg(xsrc), a, mir_op_none(), 4, 0, 0)) {
          return 0;
        }
      } else {
        if (!mir_emit_fmov(fn, mir_op_vreg(xsrc), a, 4)) {
          return 0;
        }
      }
      if (is_f16) {
        MirVregId xh = mir_new_vreg(fn, MIR_RC_XMM, 4);
        if (xh == MIR_VREG_NONE) {
          fn->has_error = 1;
          return 0;
        }
        if (!mir_emit1(fn, MIR_CVTPS2PH, mir_op_vreg(xh), mir_op_vreg(xsrc), mir_op_none(), 4, 0, 0)) {
          return 0;
        }
        return mir_emit1(fn, MIR_CVTPH2PS, dst, mir_op_vreg(xh), mir_op_none(), 4, 0, 0);
      }
      MirVregId gbits = mir_new_vreg(fn, MIR_RC_GP, 8);
      MirVregId gdst = mir_new_vreg(fn, MIR_RC_GP, 8);
      MirVregId xdst = mir_new_vreg(fn, MIR_RC_XMM, 4);
      if (gbits == MIR_VREG_NONE || gdst == MIR_VREG_NONE || xdst == MIR_VREG_NONE) {
        fn->has_error = 1;
        return 0;
      }
      if (!mir_emit1(fn, MIR_MOVD_TO_GP, mir_op_vreg(gbits), mir_op_vreg(xsrc), mir_op_none(), 4, 0, 0) ||
          !mir_emit_bf16_narrow(fn, gbits, gdst) ||
          !mir_emit1(fn, MIR_SHL, mir_op_vreg(gdst), mir_op_vreg(gdst), mir_op_imm(16), 8, 0, 0) ||
          !mir_emit1(fn, MIR_MOVD_TO_XMM, mir_op_vreg(xdst), mir_op_vreg(gdst), mir_op_none(), 4, 0, 0)) {
        return 0;
      }
      return mir_emit_fmov(fn, dst, mir_op_vreg(xdst), 4);
    }
    if (dfb == sfb) {
      return mir_emit_fmov(fn, dst, a, dfb / 8);
    }
    return mir_emit1(fn, MIR_CVTF2F, dst, a, mir_op_none(), dfb / 8, 0, 0);
  }
  *crossed = 0;
  return 0;
}

static int mir_lower_cast(MirFunction *fn, CodeGenerator *g,
                        BinaryFunctionContext *ctx, MirNameMap *map,
                        const IRInstruction *in,
                        const MirGlobalWriteback *wb, int *handled) {
  (void)g;
  (void)ctx;
  (void)map;
  (void)wb;
  *handled = 1;
  switch (in->op) {
  case IR_OP_CAST: {
    MirOperand dst = mir_value_operand(fn, g, ctx, map, &in->dest);
    MirOperand a = mir_value_operand(fn, g, ctx, map, &in->lhs);
    int crossed = 0;
    int converted =
        mir_lower_cast_across_banks(fn, g, ctx, in, dst, a, &crossed);
    if (crossed) {
      return converted;
    }
    const MtlcType *dt = (in->text && g->ir_program)
                   ? code_generator_named_type(g, in->text)
                   : NULL;
    if (!dt) {
      dt = code_generator_binary_get_operand_type_in_context(g, ctx, &in->dest);
    }
    int dw = dt ? code_generator_binary_resolved_type_scalar_size(dt) : 8;
    int dsigned = dt ? code_generator_binary_resolved_type_is_signed_integer(dt)
                     : 1;
    if (dw != 1 && dw != 2 && dw != 4 && dw != 8) {
      dw = 8;
    }
    const MtlcType *st = code_generator_binary_get_operand_type_in_context(g, ctx, &in->lhs);
    int sw = st ? code_generator_binary_resolved_type_scalar_size(st) : 0;
    int ssigned = st ? code_generator_binary_resolved_type_is_signed_integer(st)
                     : 1;
    int swf = st ? code_generator_binary_resolved_type_float_bits(st) : 0;
    if ((sw == 1 || sw == 2 || sw == 4) && swf == 0 && dw >= sw) {
      int extend_signed = (dw == sw) ? dsigned : ssigned;
      if (extend_signed && !dsigned && dw < 8 && dw > sw) {
        MirVregId widened = mir_new_vreg(fn, MIR_RC_GP, 8);
        if (widened == MIR_VREG_NONE ||
            !mir_emit1(fn, MIR_MOVSX, mir_op_vreg(widened), a, mir_op_none(),
                       sw, 0, 0)) {
          fn->has_error = 1;
          return 0;
        }
        return mir_emit1(fn, MIR_MOVZX, dst, mir_op_vreg(widened),
                         mir_op_none(), dw, 1, 0);
      }
      return mir_emit1(fn, extend_signed ? MIR_MOVSX : MIR_MOVZX, dst, a,
                       mir_op_none(), sw, !extend_signed, 0);
    }
    if (dw == 8) {
      return mir_emit1(fn, MIR_MOV, dst, a, mir_op_none(), 8, 0, 0);
    }
    return mir_emit1(fn, dsigned ? MIR_MOVSX : MIR_MOVZX, dst, a, mir_op_none(),
                     dw, !dsigned, 0);
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int mir_lower_load(MirFunction *fn, CodeGenerator *g,
                        BinaryFunctionContext *ctx, MirNameMap *map,
                        const IRInstruction *in,
                        const MirGlobalWriteback *wb, int *handled) {
  (void)g;
  (void)ctx;
  (void)map;
  (void)wb;
  *handled = 1;
  switch (in->op) {
  case IR_OP_LOAD: {
    if (in->lhs.kind == IR_OPERAND_STRING) {
      MirOperand dst = mir_value_operand(fn, g, ctx, map, &in->dest);
      const char *s = in->lhs.name ? in->lhs.name : "";
      return mir_emit1(fn, MIR_LEA_CSTR, dst, mir_op_symbol(s), mir_op_none(),
                       8, 0, 0);
    }
    MirOperand addr = mir_address_operand(fn, g, ctx, map, &in->lhs);
    int size = code_generator_binary_get_access_size(g, ctx, &in->rhs);
    if (size <= 0 || addr.kind != MIR_OPK_VREG) {
      fn->has_error = 1;
      return 0;
    }
    if (size == 8 && ir_operand_is_symbol(&in->dest)) {
      const IRFunction *lirf =
          ctx && ctx->function_name
              ? code_generator_find_ir_function_binary(g, ctx->function_name)
              : NULL;
      if (mir_name_is_string_local(g, lirf, in->dest.name)) {
        MirVregId ptr = mir_new_vreg(fn, MIR_RC_GP, 8);
        MirOperand dsym = mir_value_operand(fn, g, ctx, map, &in->dest);
        if (ptr == MIR_VREG_NONE || dsym.kind != MIR_OPK_VREG) {
          fn->has_error = 1;
          return 0;
        }
        fn->vregs[dsym.vreg].address_taken = 1;
        if (fn->vregs[dsym.vreg].home_bytes < 16) {
          fn->vregs[dsym.vreg].home_bytes = 16;
        }
        MirVregId db = mir_new_vreg(fn, MIR_RC_GP, 8);
        if (db == MIR_VREG_NONE ||
            !mir_emit1(fn, MIR_MOV, mir_op_vreg(ptr),
                       mir_op_mem_vreg(addr.vreg, MIR_VREG_NONE, 1, 0),
                       mir_op_none(), 8, 1, 0) ||
            !mir_emit1(fn, MIR_LEA_LOCAL, mir_op_vreg(db), dsym, mir_op_none(),
                       8, 0, 0) ||
            !mir_emit_struct_copy(fn, db, ptr, 16)) {
          return 0;
        }
        return 1;
      }
    }
    MirOperand dst = mir_value_operand(fn, g, ctx, map, &in->dest);
    MirOperand mem = mir_op_mem_vreg(addr.vreg, MIR_VREG_NONE, 1, 0);
    if (in->is_float && size == 2 &&
        (in->alias_class == IR_ALIAS_CLASS_F16 ||
         in->alias_class == IR_ALIAS_CLASS_BF16)) {
      MirVregId gtmp = mir_new_vreg(fn, MIR_RC_GP, 8);
      MirVregId xtmp = mir_new_vreg(fn, MIR_RC_XMM, 4);
      if (gtmp == MIR_VREG_NONE || xtmp == MIR_VREG_NONE) {
        fn->has_error = 1;
        return 0;
      }
      if (!mir_emit1(fn, MIR_MOV, mir_op_vreg(gtmp), mem, mir_op_none(), 2, 1, 0)) {
        return 0;
      }
      if (in->alias_class == IR_ALIAS_CLASS_F16) {
        if (!mir_emit1(fn, MIR_MOVD_TO_XMM, mir_op_vreg(xtmp), mir_op_vreg(gtmp), mir_op_none(), 4, 0, 0)) {
          return 0;
        }
        return mir_emit1(fn, MIR_CVTPH2PS, dst, mir_op_vreg(xtmp), mir_op_none(), 4, 0, 0);
      }
      if (!mir_emit1(fn, MIR_SHL, mir_op_vreg(gtmp), mir_op_vreg(gtmp), mir_op_imm(16), 8, 0, 0)) {
        return 0;
      }
      return mir_emit1(fn, MIR_MOVD_TO_XMM, dst, mir_op_vreg(gtmp), mir_op_none(), 4, 0, 0);
    }
    if (in->is_float) {
      int fb = code_generator_binary_instruction_result_float_bits(g, ctx, in);
      return mir_emit_fmov(fn, dst, mem, fb ? fb / 8 : size);
    }
    int sign_ext = !in->is_unsigned &&
                   code_generator_binary_load_needs_sign_extend(g, ctx,
                                                               &in->dest, size);
    return mir_emit1(fn, MIR_MOV, dst, mem, mir_op_none(), size,
                     sign_ext ? 0 : 1, 0);
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int mir_lower_store(MirFunction *fn, CodeGenerator *g,
                        BinaryFunctionContext *ctx, MirNameMap *map,
                        const IRInstruction *in,
                        const MirGlobalWriteback *wb, int *handled) {
  (void)g;
  (void)ctx;
  (void)map;
  (void)wb;
  *handled = 1;
  switch (in->op) {
  case IR_OP_STORE: {
    MirOperand addr = mir_address_operand(fn, g, ctx, map, &in->dest);
    int size = code_generator_binary_get_access_size(g, ctx, &in->rhs);
    if (size <= 0 || addr.kind != MIR_OPK_VREG) {
      fn->has_error = 1;
      return 0;
    }
    if (size != 1 && size != 2 && size != 4 && size != 8) {
      MirOperand src_base = mir_value_operand(fn, g, ctx, map, &in->lhs);
      if (addr.kind != MIR_OPK_VREG || src_base.kind != MIR_OPK_VREG) {
        fn->has_error = 1;
        return 0;
      }
      return mir_emit_struct_copy(fn, addr.vreg, src_base.vreg, size);
    }
    MirOperand mem = mir_op_mem_vreg(addr.vreg, MIR_VREG_NONE, 1, 0);
    if (in->is_float && size == 2 &&
        (in->alias_class == IR_ALIAS_CLASS_F16 ||
         in->alias_class == IR_ALIAS_CLASS_BF16)) {
      MirOperand fval = coerce_float_operand(fn, g, ctx, map, &in->lhs, 4);
      MirVregId xsrc = mir_new_vreg(fn, MIR_RC_XMM, 4);
      if (xsrc == MIR_VREG_NONE) {
        fn->has_error = 1;
        return 0;
      }
      if (!mir_emit_fmov(fn, mir_op_vreg(xsrc), fval, 4)) {
        return 0;
      }
      if (in->alias_class == IR_ALIAS_CLASS_F16) {
        MirVregId xdst = mir_new_vreg(fn, MIR_RC_XMM, 4);
        MirVregId gdst = mir_new_vreg(fn, MIR_RC_GP, 8);
        if (xdst == MIR_VREG_NONE || gdst == MIR_VREG_NONE) {
          fn->has_error = 1;
          return 0;
        }
        if (!mir_emit1(fn, MIR_CVTPS2PH, mir_op_vreg(xdst), mir_op_vreg(xsrc), mir_op_none(), 4, 0, 0)) {
          return 0;
        }
        if (!mir_emit1(fn, MIR_MOVD_TO_GP, mir_op_vreg(gdst), mir_op_vreg(xdst), mir_op_none(), 4, 0, 0)) {
          return 0;
        }
        return mir_emit1(fn, MIR_MOV, mem, mir_op_vreg(gdst), mir_op_none(), 2, 0, 0);
      }
      MirVregId gbits = mir_new_vreg(fn, MIR_RC_GP, 8);
      MirVregId gdst = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (gbits == MIR_VREG_NONE || gdst == MIR_VREG_NONE) {
        fn->has_error = 1;
        return 0;
      }
      if (!mir_emit1(fn, MIR_MOVD_TO_GP, mir_op_vreg(gbits), mir_op_vreg(xsrc), mir_op_none(), 4, 0, 0) ||
          !mir_emit_bf16_narrow(fn, gbits, gdst)) {
        return 0;
      }
      return mir_emit1(fn, MIR_MOV, mem, mir_op_vreg(gdst), mir_op_none(), 2, 0, 0);
    }
    if (in->is_float) {
      MirOperand fval =
          coerce_float_operand(fn, g, ctx, map, &in->lhs, size);
      return mir_emit_fmov(fn, mem, fval, size);
    }
    if (size == 8 &&
        (in->lhs.kind == IR_OPERAND_SYMBOL || in->lhs.kind == IR_OPERAND_TEMP) &&
        in->lhs.name) {
      const IRFunction *sirf =
          ctx && ctx->function_name
              ? code_generator_find_ir_function_binary(g, ctx->function_name)
              : NULL;
      int hsz = (in->lhs.kind == IR_OPERAND_SYMBOL)
                    ? (mir_name_is_string_local(g, sirf, in->lhs.name) ? 16 : 0)
                    : mir_struct_temp_size(g, sirf, in->lhs.name);
      if (hsz > 0) {
        MirVregId sb =
            mir_emit_indirect_source_addr(fn, g, ctx, map, sirf, &in->lhs, hsz);
        if (sb == MIR_VREG_NONE) {
          return 0;
        }
        return mir_emit1(fn, MIR_MOV, mem, mir_op_vreg(sb), mir_op_none(), 8, 0,
                         0);
      }
    }
    MirOperand val = mir_value_operand(fn, g, ctx, map, &in->lhs);
    return mir_emit1(fn, MIR_MOV, mem, val, mir_op_none(), size, 0, 0);
  }

  case IR_OP_PREFETCH: {
    MirOperand addr = mir_address_operand(fn, g, ctx, map, &in->lhs);
    if (addr.kind != MIR_OPK_VREG) {
      fn->has_error = 1;
      return 0;
    }
    MirOperand mem = mir_op_mem_vreg(addr.vreg, MIR_VREG_NONE, 1, 0);
    return mir_emit1(fn, MIR_PREFETCH, mir_op_none(), mem, mir_op_none(), 8, 0,
                     0);
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int mir_lower_select(MirFunction *fn, CodeGenerator *g,
                        BinaryFunctionContext *ctx, MirNameMap *map,
                        const IRInstruction *in,
                        const MirGlobalWriteback *wb, int *handled) {
  (void)g;
  (void)ctx;
  (void)map;
  (void)wb;
  *handled = 1;
  switch (in->op) {
  case IR_OP_SELECT: {
    MirOperand cond = mir_value_operand(fn, g, ctx, map, &in->lhs);
    MirOperand then_v = mir_value_operand(fn, g, ctx, map, &in->rhs);
    MirOperand else_v = mir_value_operand(fn, g, ctx, map, &in->arguments[0]);
    MirOperand dest = mir_value_operand(fn, g, ctx, map, &in->dest);
    MirVregId cond_r = mir_new_vreg(fn, MIR_RC_GP, 8);
    MirVregId then_r = mir_new_vreg(fn, MIR_RC_GP, 8);
    MirVregId res_r = mir_new_vreg(fn, MIR_RC_GP, 8);
    long cmp_at =
        fn->ir_function
            ? mir_select_condition_compare(fn->ir_function, fn->temp_uses, in)
            : -1;
    if (cond_r == MIR_VREG_NONE || then_r == MIR_VREG_NONE ||
        res_r == MIR_VREG_NONE) {
      return 0;
    }
    if (cmp_at >= 0) {
      const IRInstruction *cmp = &fn->ir_function->instructions[cmp_at];
      int uns = cmp->is_unsigned || mir_operand_is_unsigned(g, ctx, &cmp->lhs) ||
                mir_operand_is_unsigned(g, ctx, &cmp->rhs);
      unsigned char false_cc = 0;
      if (mir_false_jcc(cmp->text, uns, &false_cc)) {
        MirOperand ca = mir_value_operand(fn, g, ctx, map, &cmp->lhs);
        MirOperand cb = mir_value_operand(fn, g, ctx, map, &cmp->rhs);
        int w = mir_int_compare_width(g, ctx, cmp->text, &cmp->lhs, &cmp->rhs);
        unsigned char true_cc = (unsigned char)(false_cc ^ 1u);
        if (!mir_emit1(fn, MIR_MOV, mir_op_vreg(then_r), then_v, mir_op_none(),
                       8, 0, 0) ||
            !mir_emit1(fn, MIR_MOV, mir_op_vreg(res_r), else_v, mir_op_none(),
                       8, 0, 0) ||
            !mir_emit1(fn, MIR_CMP, mir_op_none(), ca, cb, w, uns, 0) ||
            !mir_emit1(fn, MIR_CMOVCC, mir_op_vreg(res_r), mir_op_vreg(then_r),
                       mir_op_none(), 8, 0, true_cc)) {
          return 0;
        }
        return mir_emit1(fn, MIR_MOV, dest, mir_op_vreg(res_r), mir_op_none(),
                         8, 0, 0);
      }
    }
    if (!mir_emit1(fn, MIR_MOV, mir_op_vreg(cond_r), cond, mir_op_none(), 8, 0,
                   0) ||
        !mir_emit1(fn, MIR_MOV, mir_op_vreg(then_r), then_v, mir_op_none(), 8,
                   0, 0) ||
        !mir_emit1(fn, MIR_MOV, mir_op_vreg(res_r), else_v, mir_op_none(), 8, 0,
                   0) ||
        !mir_emit1(fn, MIR_CMOV, mir_op_vreg(res_r), mir_op_vreg(cond_r),
                   mir_op_vreg(then_r), 8, 0, 0)) {
      return 0;
    }
    return mir_emit1(fn, MIR_MOV, dest, mir_op_vreg(res_r), mir_op_none(), 8, 0,
                     0);
  }

  case IR_OP_ROTATE_ADD: {
    MirOperand next = mir_value_operand(fn, g, ctx, map, &in->dest);
    MirOperand a = mir_value_operand(fn, g, ctx, map, &in->lhs);
    MirOperand b = mir_value_operand(fn, g, ctx, map, &in->rhs);
    if (!mir_emit1(fn, MIR_ADD, next, a, b, 8, 0, 0)) {
      return 0;
    }
    int signed_home = 0;
    int cw = mir_dest_integer_narrow_width(g, ctx, &in->dest, &signed_home);
    if (cw && !mir_emit1(fn, signed_home ? MIR_MOVSX : MIR_MOVZX, next, next,
                         mir_op_none(), cw, !signed_home, 0)) {
      return 0;
    }
    return mir_emit1(fn, MIR_MOV, a, b, mir_op_none(), 8, 0, 0) &&
           mir_emit1(fn, MIR_MOV, b, next, mir_op_none(), 8, 0, 0);
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int mir_lower_alloc(MirFunction *fn, CodeGenerator *g,
                        BinaryFunctionContext *ctx, MirNameMap *map,
                        const IRInstruction *in,
                        const MirGlobalWriteback *wb, int *handled) {
  (void)g;
  (void)ctx;
  (void)map;
  (void)wb;
  *handled = 1;
  switch (in->op) {
  case IR_OP_NEW: {
    const BinaryAbi *nabi = code_generator_binary_active_abi();
    MirOperand sz;
    if (in->rhs.kind == IR_OPERAND_INT && in->rhs.int_value > 0) {
      sz = mir_op_imm(in->rhs.int_value);
    } else if (in->rhs.kind == IR_OPERAND_NONE ||
               in->rhs.kind == IR_OPERAND_INT) {
      sz = mir_op_imm(8);
    } else {
      sz = mir_value_operand(fn, g, ctx, map, &in->rhs);
    }
    if (in->lhs.kind == IR_OPERAND_INT) {
      if (!code_generator_binary_declare_external_symbol(
              g, "mettle_aligned_zeroed")) {
        fn->has_error = 1;
        return 0;
      }
      if (!mir_emit1(fn, MIR_MOV,
                     mir_op_phys(nabi->int_param_registers[0], MIR_RC_GP), sz,
                     mir_op_none(), 8, 0, 0) ||
          !mir_emit1(fn, MIR_MOV,
                     mir_op_phys(nabi->int_param_registers[1], MIR_RC_GP),
                     mir_op_imm(in->lhs.int_value), mir_op_none(), 8, 0, 0) ||
          !mir_emit1(fn, MIR_CALL, mir_op_symbol("mettle_aligned_zeroed"),
                     mir_op_none(), mir_op_none(), 8, 0, 0)) {
        return 0;
      }
    } else if (nabi->shadow_space_size > 0) {
      if (!mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_R8, MIR_RC_GP), sz,
                     mir_op_none(), 8, 0, 0) ||
          !mir_emit1(fn, MIR_HEAP_NEW, mir_op_none(), mir_op_none(),
                     mir_op_none(), 8, 0, 0)) {
        return 0;
      }
    } else {
      if (!code_generator_binary_declare_external_symbol(g, "calloc")) {
        fn->has_error = 1;
        return 0;
      }
      if (!mir_emit1(fn, MIR_MOV,
                     mir_op_phys(nabi->int_param_registers[0], MIR_RC_GP),
                     mir_op_imm(1), mir_op_none(), 8, 0, 0) ||
          !mir_emit1(fn, MIR_MOV,
                     mir_op_phys(nabi->int_param_registers[1], MIR_RC_GP), sz,
                     mir_op_none(), 8, 0, 0) ||
          !mir_emit1(fn, MIR_CALL, mir_op_symbol("calloc"), mir_op_none(),
                     mir_op_none(), 8, 0, 0)) {
        return 0;
      }
    }
    MirOperand ndst = mir_value_operand(fn, g, ctx, map, &in->dest);
    return mir_emit1(fn, MIR_MOV, ndst, mir_op_phys(BINARY_GP_RAX, MIR_RC_GP),
                     mir_op_none(), 8, 0, 0);
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int mir_emit_ret(MirFunction *fn) {
  return mir_emit1(fn, MIR_RET, mir_op_none(), mir_op_none(), mir_op_none(), 8,
                   0, 0);
}

static const IRFunction *mir_returning_ir_function(CodeGenerator *g,
                                                   BinaryFunctionContext *ctx) {
  return ctx && ctx->function_name
             ? code_generator_find_ir_function_binary(g, ctx->function_name)
             : NULL;
}

static MirVregId mir_emit_packed_value_addr(MirFunction *fn, CodeGenerator *g,
                                            BinaryFunctionContext *ctx,
                                            MirNameMap *map,
                                            const IROperand *op);

static int mir_return_sysv_registers(MirFunction *fn, CodeGenerator *g,
                                     BinaryFunctionContext *ctx,
                                     MirNameMap *map, const IRInstruction *in,
                                     const MirGlobalWriteback *wb) {
  const IRFunction *returning = mir_returning_ir_function(g, ctx);
  MirVregId base =
      fn->sysv_return_size <= 8 &&
              !mir_indirect_source_is_supported(g, returning, &in->lhs)
          ? mir_emit_packed_value_addr(fn, g, ctx, map, &in->lhs)
          : mir_emit_indirect_source_addr(fn, g, ctx, map, returning,
                                          &in->lhs, fn->sysv_return_size);
  MirVregId parts[2] = {MIR_VREG_NONE, MIR_VREG_NONE};
  int ints = 0;
  int sses = 0;

  if (base == MIR_VREG_NONE) {
    return 0;
  }
  for (int e = 0; e < fn->sysv_return_eightbytes; e++) {
    MirOperand src = mir_op_mem_vreg(base, MIR_VREG_NONE, 1, e * 8);
    parts[e] = mir_new_vreg(fn, fn->sysv_return_sse[e] ? MIR_RC_XMM : MIR_RC_GP,
                            8);
    if (parts[e] == MIR_VREG_NONE) {
      return 0;
    }
    if (fn->sysv_return_sse[e]) {
      if (!mir_emit_fmov(fn, mir_op_vreg(parts[e]), src, 8)) {
        return 0;
      }
    } else if (!mir_emit1(fn, MIR_MOV, mir_op_vreg(parts[e]), src,
                          mir_op_none(), 8, 0, 0)) {
      return 0;
    }
  }
  if (!mir_emit_global_writebacks(fn, g, map, wb)) {
    return 0;
  }
  for (int e = 0; e < fn->sysv_return_eightbytes; e++) {
    if (fn->sysv_return_sse[e]) {
      BinaryXmmRegister x = sses++ == 0 ? BINARY_XMM0 : BINARY_XMM1;
      if (!mir_emit_fmov(fn, mir_op_phys(x, MIR_RC_XMM), mir_op_vreg(parts[e]),
                         8)) {
        return 0;
      }
    } else {
      BinaryGpRegister r = ints++ == 0 ? BINARY_GP_RAX : BINARY_GP_RDX;
      if (!mir_emit1(fn, MIR_MOV, mir_op_phys(r, MIR_RC_GP),
                     mir_op_vreg(parts[e]), mir_op_none(), 8, 0, 0)) {
        return 0;
      }
    }
  }
  return mir_emit_ret(fn);
}

static int mir_return_indirect_copy(MirFunction *fn, CodeGenerator *g,
                                    BinaryFunctionContext *ctx,
                                    MirNameMap *map, const IRInstruction *in,
                                    const MirGlobalWriteback *wb) {
  MirVregId src_base;

  if (fn->indirect_return_vreg == MIR_VREG_NONE) {
    fn->has_error = 1;
    return 0;
  }
  src_base = mir_emit_indirect_source_addr(fn, g, ctx, map,
                                           mir_returning_ir_function(g, ctx),
                                           &in->lhs,
                                           fn->indirect_return_size);
  if (src_base == MIR_VREG_NONE ||
      !mir_emit_struct_copy(fn, fn->indirect_return_vreg, src_base,
                            fn->indirect_return_size) ||
      !mir_emit_global_writebacks(fn, g, map, wb) ||
      !mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RAX, MIR_RC_GP),
                 mir_op_vreg(fn->indirect_return_vreg), mir_op_none(), 8, 0,
                 0)) {
    return 0;
  }
  return mir_emit_ret(fn);
}

static int mir_return_float_value(MirFunction *fn, MirOperand src,
                                  int value_bits) {
  int want = fn->float_return_bits ? fn->float_return_bits : value_bits;

  if (want != value_bits) {
    MirVregId tmp = mir_new_vreg(fn, MIR_RC_XMM, want / 8);
    if (tmp == MIR_VREG_NONE ||
        !mir_emit1(fn, MIR_CVTF2F, mir_op_vreg(tmp), src, mir_op_none(),
                   want / 8, 0, 0)) {
      return 0;
    }
    src = mir_op_vreg(tmp);
  }
  return mir_emit_fmov(fn, mir_op_phys(BINARY_XMM0, MIR_RC_XMM), src,
                       want / 8);
}

static int mir_return_scalar_value(MirFunction *fn, CodeGenerator *g,
                                   BinaryFunctionContext *ctx, MirNameMap *map,
                                   const IRInstruction *in) {
  MirOperand src = mir_value_operand(fn, g, ctx, map, &in->lhs);
  int float_bits = code_generator_binary_operand_float_bits(g, ctx, &in->lhs);
  int narrow = fn->scalar_return_width == 1 || fn->scalar_return_width == 2 ||
               fn->scalar_return_width == 4;

  if (float_bits) {
    return mir_return_float_value(fn, src, float_bits);
  }
  if (narrow && !mir_return_literal_is_canonical(fn, &in->lhs)) {
    return mir_emit1(fn, fn->scalar_return_signed ? MIR_MOVSX : MIR_MOVZX,
                     mir_op_phys(BINARY_GP_RAX, MIR_RC_GP), src, mir_op_none(),
                     fn->scalar_return_width, !fn->scalar_return_signed, 0);
  }
  return mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RAX, MIR_RC_GP), src,
                   mir_op_none(), 8, 0, 0);
}

static int mir_lower_return(MirFunction *fn, CodeGenerator *g,
                            BinaryFunctionContext *ctx, MirNameMap *map,
                            const IRInstruction *in,
                            const MirGlobalWriteback *wb, int *handled) {
  int indirect_value = in->lhs.kind == IR_OPERAND_SYMBOL ||
                       in->lhs.kind == IR_OPERAND_TEMP ||
                       in->lhs.kind == IR_OPERAND_STRING;

  *handled = in->op == IR_OP_RETURN;
  if (!*handled) {
    return 0;
  }
  if (fn->returns_sysv_registers && in->lhs.kind != IR_OPERAND_NONE) {
    return mir_return_sysv_registers(fn, g, ctx, map, in, wb);
  }
  if (!fn->returns_indirect && in->lhs.kind == IR_OPERAND_STRING) {
    if (!mir_emit_global_writebacks(fn, g, map, wb) ||
        !mir_emit1(fn, MIR_LEA_CSTR, mir_op_phys(BINARY_GP_RAX, MIR_RC_GP),
                   mir_op_symbol(in->lhs.name ? in->lhs.name : ""),
                   mir_op_none(), 8, 0, 0)) {
      return 0;
    }
    return mir_emit_ret(fn);
  }
  if (fn->returns_indirect && in->lhs.kind == IR_OPERAND_NONE) {
    if (!mir_emit_global_writebacks(fn, g, map, wb)) {
      return 0;
    }
    if (fn->indirect_return_vreg != MIR_VREG_NONE &&
        !mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RAX, MIR_RC_GP),
                   mir_op_vreg(fn->indirect_return_vreg), mir_op_none(), 8, 0,
                   0)) {
      return 0;
    }
    return mir_emit_ret(fn);
  }
  if (fn->returns_indirect && indirect_value) {
    return mir_return_indirect_copy(fn, g, ctx, map, in, wb);
  }
  if (!mir_emit_global_writebacks(fn, g, map, wb)) {
    return 0;
  }
  if (in->lhs.kind != IR_OPERAND_NONE &&
      !mir_return_scalar_value(fn, g, ctx, map, in)) {
    return 0;
  }
  return mir_emit_ret(fn);
}

typedef struct {
  MirFunction *fn;
  CodeGenerator *g;
  BinaryFunctionContext *ctx;
  MirNameMap *map;
  const IRInstruction *in;
  const BinaryAbi *abi;
  const CgSym *call_callee;
  const BinaryArgLocation *locs;
  const int *indirect_off;
  const int *arg_is_float;
  int hidden;
  const size_t *first_slot;
  const BinarySysvAggregate *sysv;
  const MirVregId *agg_base;
  const int *float_bits_in_gp;
} MirCallArgs;

static MirOperand mir_float_bits_operand(MirFunction *fn, CodeGenerator *g,
                                         BinaryFunctionContext *ctx,
                                         MirNameMap *map,
                                         const IROperand *arg);

static int mir_sysv_arg_is_packed_value(CodeGenerator *g,
                                        const IRInstruction *in, size_t a) {
  const CgSym *callee =
      g->ir_program ? code_generator_lookup_symbol(g, in->text) : NULL;
  MtlcType *pt = (callee && callee->kind == CG_SYM_FUNCTION &&
                  callee->data.function.parameter_types &&
                  a < callee->data.function.parameter_count)
                     ? callee->data.function.parameter_types[a]
                     : NULL;
  return pt && code_generator_type_is_aggregate(pt) &&
         code_generator_abi_classify(pt) != ABI_PASS_INDIRECT &&
         code_generator_abi_type_size(pt) <= 8 &&
         mir_arg_kind_is_value(&in->arguments[a], 0, 0);
}

static int mir_call_sysv_arg_class(CodeGenerator *g, const IRInstruction *in,
                                   size_t a, BinarySysvAggregate *agg) {
  const CgSym *callee =
      g->ir_program ? code_generator_lookup_symbol(g, in->text) : NULL;
  MtlcType *pt = (callee && callee->kind == CG_SYM_FUNCTION &&
                  callee->data.function.parameter_types &&
                  a < callee->data.function.parameter_count)
                     ? callee->data.function.parameter_types[a]
                     : NULL;
  memset(agg, 0, sizeof(*agg));
  return pt && code_generator_type_is_aggregate(pt) &&
         mir_sysv_aggregate_class(g, in->text, pt, agg);
}

static int mir_lower_runtime_trap(MirFunction *fn, CodeGenerator *g,
                                  BinaryFunctionContext *ctx, MirNameMap *map,
                                  const IRInstruction *in) {
  int is_ex = strcmp(in->text, "mettle_crash_trap_ex") == 0;
  int msg_idx = is_ex ? 1 : 0;
  const char *msg = "";
  MirOperand detail = mir_op_none();
  if ((size_t)msg_idx < in->argument_count &&
      in->arguments[msg_idx].kind == IR_OPERAND_STRING &&
      in->arguments[msg_idx].name) {
    msg = in->arguments[msg_idx].name;
  }
  if (is_ex && (g->generate_stack_trace_support || g->live) &&
      in->argument_count >= 4) {
    MirOperand second = mir_value_operand(fn, g, ctx, map, &in->arguments[3]);
    if (!mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_R10, MIR_RC_GP), second,
                   mir_op_none(), 8, 0, 0)) {
      return 0;
    }
    detail = mir_value_operand(fn, g, ctx, map, &in->arguments[2]);
  }
  return mir_emit1(fn, MIR_TRAP, mir_op_none(), mir_op_symbol(msg), detail, 8,
                   0, 0);
}

static int mir_call_is_runtime_hook(const IRInstruction *in) {
  return in->text && (strncmp(in->text, "mettle_profile_", 15) == 0 ||
                      strncmp(in->text, "mettle_dbg_", 11) == 0);
}

static int mir_runtime_hook_is_supported(const IRInstruction *in) {
  const BinaryAbi *abi = code_generator_binary_active_abi();
  if (in->dest.kind != IR_OPERAND_NONE) {
    mir_call_trace("hook_dest");
    return 0;
  }
  if (in->argument_count > abi->int_param_count) {
    mir_call_trace("hook_args>registers");
    return 0;
  }
  for (size_t a = 0; a < in->argument_count; a++) {
    int kind = in->arguments[a].kind;
    if (kind != IR_OPERAND_INT && kind != IR_OPERAND_TEMP &&
        kind != IR_OPERAND_SYMBOL) {
      mir_call_trace("hook_arg_kind");
      return 0;
    }
  }
  return 1;
}

static int mir_lower_runtime_hook(MirFunction *fn, CodeGenerator *g,
                                  BinaryFunctionContext *ctx, MirNameMap *map,
                                  const IRInstruction *in) {
  const BinaryAbi *abi = code_generator_binary_active_abi();
  if (!code_generator_binary_declare_external_symbol(g, in->text)) {
    fn->has_error = 1;
    return 0;
  }
  for (size_t a = 0; a < in->argument_count; a++) {
    MirOperand value = mir_value_operand(fn, g, ctx, map, &in->arguments[a]);
    if (!mir_emit1(fn, MIR_MOV,
                   mir_op_phys(abi->int_param_registers[a], MIR_RC_GP), value,
                   mir_op_none(), 8, 0, 0)) {
      return 0;
    }
  }
  return mir_emit1(fn, MIR_CALL, mir_op_symbol(in->text), mir_op_none(),
                   mir_op_none(), 8, 0, 0);
}

static int mir_lower_syscall(MirFunction *fn, CodeGenerator *g,
                             BinaryFunctionContext *ctx, MirNameMap *map,
                             const IRInstruction *in) {
  const BinaryGpRegister *registers = NULL;
  size_t register_count = 0;
  size_t stacked = 0;
  size_t arguments = 0;

  if (!mir_syscall_operand_split(in, &registers, &register_count, &stacked)) {
    fn->has_error = 1;
    return 0;
  }
  arguments = in->argument_count - 1;
  if (stacked > 0) {
    const BinaryAbi *abi = code_generator_binary_active_abi();
    int needed = MIR_SYSCALL_NT_STACK_OFFSET - abi->shadow_space_size +
                 (int)(stacked * 8u);
    if (needed > fn->outgoing_stack_bytes) {
      fn->outgoing_stack_bytes = needed;
    }
    for (size_t k = 0; k < stacked; k++) {
      MirOperand value = mir_value_operand(
          fn, g, ctx, map, &in->arguments[register_count + 1 + k]);
      if (!mir_emit1(fn, MIR_STORE_OUTARG, mir_op_none(), value,
                     mir_op_imm(MIR_SYSCALL_NT_STACK_OFFSET + (int)(k * 8u)), 8,
                     0, 0)) {
        return 0;
      }
    }
  }
  for (size_t k = 0; k < arguments && k < register_count; k++) {
    if (registers[k] == BINARY_GP_R10) {
      continue;
    }
    MirOperand value = mir_value_operand(fn, g, ctx, map, &in->arguments[k + 1]);
    if (!mir_emit1(fn, MIR_MOV, mir_op_phys(registers[k], MIR_RC_GP), value,
                   mir_op_none(), 8, 0, 0)) {
      return 0;
    }
  }
  {
    MirOperand number = mir_value_operand(fn, g, ctx, map, &in->arguments[0]);
    if (!mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RAX, MIR_RC_GP), number,
                   mir_op_none(), 8, 0, 0)) {
      return 0;
    }
  }
  for (size_t k = 0; k < arguments && k < register_count; k++) {
    if (registers[k] != BINARY_GP_R10) {
      continue;
    }
    MirOperand value = mir_value_operand(fn, g, ctx, map, &in->arguments[k + 1]);
    if (!mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_R10, MIR_RC_GP), value,
                   mir_op_none(), 8, 0, 0)) {
      return 0;
    }
  }
  if (!mir_emit1(fn, MIR_SYSCALL, mir_op_none(), mir_op_none(), mir_op_none(),
                 8, 0, 0)) {
    return 0;
  }
  if (in->dest.kind != IR_OPERAND_TEMP && in->dest.kind != IR_OPERAND_SYMBOL) {
    return 1;
  }
  {
    MirOperand destination = mir_value_operand(fn, g, ctx, map, &in->dest);
    return mir_emit1(fn, MIR_MOV, destination,
                     mir_op_phys(BINARY_GP_RAX, MIR_RC_GP), mir_op_none(), 8, 0,
                     0);
  }
}

static int mir_emit_string_literal_arg(MirFunction *fn, const IROperand *arg,
                                       MtlcType *pt, MirOperand dst) {
  MirOperand lit = mir_op_symbol(arg->name ? arg->name : "");
  if (code_generator_binary_type_is_cstring(pt)) {
    return mir_emit1(fn, MIR_LEA_CSTR, dst, lit, mir_op_none(), 8, 0, 0);
  }
  lit.imm = (long long)ir_operand_string_length(arg);
  return mir_emit1(fn, MIR_LEA_STRLIT, dst, lit, mir_op_none(), 8, 0, 0);
}

static MirOperand mir_call_arg_operand(MirFunction *fn, CodeGenerator *g,
                                       BinaryFunctionContext *ctx,
                                       MirNameMap *map, const IROperand *arg) {
  if (arg->kind == IR_OPERAND_SYMBOL && arg->name &&
      (mir_name_is_string_local(g, fn->ir_function, arg->name) ||
       mir_name_is_global_aggregate(g, fn->ir_function, arg->name))) {
    int size = mir_untyped_aggregate_arg_size(g, fn->ir_function, arg);
    MirVregId home = mir_emit_indirect_source_addr(fn, g, ctx, map,
                                                   fn->ir_function, arg,
                                                   size > 0 ? size : 16);
    if (home == MIR_VREG_NONE) {
      fn->has_error = 1;
      return mir_op_none();
    }
    return mir_op_vreg(home);
  }
  return mir_gp_value_operand(fn, g, ctx, map, arg);
}

static int mir_marshal_stack_args(const MirCallArgs *c) {
  MirFunction *fn = c->fn;
  CodeGenerator *g = c->g;
  BinaryFunctionContext *ctx = c->ctx;
  MirNameMap *map = c->map;
  const IRInstruction *in = c->in;
  const BinaryAbi *abi = c->abi;
  const CgSym *call_callee = c->call_callee;
  const BinaryArgLocation *locs = c->locs;
  const int *indirect_off = c->indirect_off;
  const int *arg_is_float = c->arg_is_float;
  (void)g;
  (void)ctx;
  (void)map;
  (void)abi;
  (void)call_callee;
  (void)indirect_off;
  (void)arg_is_float;
  for (size_t a = 0; a < in->argument_count; a++) {
    size_t s = c->first_slot[a];
    if (c->sysv[a].size > 0) {
      if (c->sysv[a].in_memory) {
        MirVregId dst = mir_new_vreg(fn, MIR_RC_GP, 8);
        if (locs[s].kind != BINARY_ARG_ON_STACK || dst == MIR_VREG_NONE ||
            !mir_emit1(fn, MIR_LEA_OUTARG, mir_op_vreg(dst),
                       mir_op_imm(locs[s].stack_offset), mir_op_imm(1), 8, 0,
                       0) ||
            !mir_emit_struct_copy(fn, dst, c->agg_base[a],
                                  (int)c->sysv[a].size)) {
          return 0;
        }
        continue;
      }
      for (size_t e = 0; e < c->sysv[a].eightbyte_count; e++) {
        MirVregId t;
        if (locs[s + e].kind != BINARY_ARG_ON_STACK) {
          continue;
        }
        t = mir_new_vreg(fn, MIR_RC_GP, 8);
        if (t == MIR_VREG_NONE ||
            !mir_emit1(fn, MIR_MOV, mir_op_vreg(t),
                       mir_op_mem_vreg(c->agg_base[a], MIR_VREG_NONE, 1,
                                       (int)(e * 8u)),
                       mir_op_none(), 8, 0, 0) ||
            !mir_emit1(fn, MIR_STORE_OUTARG, mir_op_none(), mir_op_vreg(t),
                       mir_op_imm(abi->shadow_space_size +
                                  locs[s + e].stack_offset),
                       8, 0, 0)) {
          return 0;
        }
      }
      continue;
    }
    if (locs[s].kind != BINARY_ARG_ON_STACK) {
      continue;
    }
    int slot = abi->shadow_space_size + locs[s].stack_offset;
    if (indirect_off[a] < 0 && arg_is_float[s]) {
      MtlcType *fpt = (call_callee && call_callee->kind == CG_SYM_FUNCTION &&
                       call_callee->data.function.parameter_types && a < call_callee->data.function.parameter_count)
                          ? call_callee->data.function.parameter_types[a]
                          : NULL;
      int pfb = fpt ? code_generator_binary_resolved_type_float_bits(fpt)
                    : mir_untyped_float_bits(g, fn->ir_function,
                                             &in->arguments[a]);
      if (pfb != 32 && pfb != 64) {
        pfb = 64;
      }
      if (!mir_emit_float_stack_arg(fn, g, ctx, map, &in->arguments[a], pfb,
                                    slot)) {
        return 0;
      }
      continue;
    }
    MirOperand val;
    if (c->float_bits_in_gp && c->float_bits_in_gp[s]) {
      val = mir_float_bits_operand(fn, g, ctx, map, &in->arguments[a]);
      if (val.kind == MIR_OPK_NONE) {
        return 0;
      }
    } else if (indirect_off[a] >= 0) {
      MirVregId t = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (t == MIR_VREG_NONE ||
          !mir_emit1(fn, MIR_LEA_OUTARG, mir_op_vreg(t),
                     mir_op_imm(indirect_off[a]), mir_op_none(), 8, 0, 0)) {
        return 0;
      }
      val = mir_op_vreg(t);
    } else if (in->arguments[a].kind == IR_OPERAND_STRING) {
      MtlcType *spt = (call_callee && call_callee->kind == CG_SYM_FUNCTION &&
                       call_callee->data.function.parameter_types &&
                       a < call_callee->data.function.parameter_count)
                          ? call_callee->data.function.parameter_types[a]
                          : NULL;
      MirVregId t = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (t == MIR_VREG_NONE ||
          !mir_emit_string_literal_arg(fn, &in->arguments[a], spt,
                                       mir_op_vreg(t))) {
        return 0;
      }
      val = mir_op_vreg(t);
    } else {
      val = mir_call_arg_operand(fn, g, ctx, map, &in->arguments[a]);
    }
    if (!mir_emit1(fn, MIR_STORE_OUTARG, mir_op_none(), val,
                   mir_op_imm(slot), 8, 0, 0)) {
      return 0;
    }
  }
  return 1;
}

static int mir_marshal_gp_args(const MirCallArgs *c) {
  MirFunction *fn = c->fn;
  CodeGenerator *g = c->g;
  BinaryFunctionContext *ctx = c->ctx;
  MirNameMap *map = c->map;
  const IRInstruction *in = c->in;
  const BinaryAbi *abi = c->abi;
  const CgSym *call_callee = c->call_callee;
  const BinaryArgLocation *locs = c->locs;
  const int *indirect_off = c->indirect_off;
  const int *arg_is_float = c->arg_is_float;
  (void)g;
  (void)ctx;
  (void)map;
  (void)abi;
  (void)call_callee;
  (void)indirect_off;
  (void)arg_is_float;
  for (size_t a = 0; a < in->argument_count; a++) {
    size_t s = c->first_slot[a];
    if (c->sysv[a].size > 0) {
      for (size_t e = 0; !c->sysv[a].in_memory &&
                         e < c->sysv[a].eightbyte_count; e++) {
        if (locs[s + e].kind != BINARY_ARG_IN_GP_REGISTER) {
          continue;
        }
        if (!mir_emit1(fn, MIR_MOV,
                       mir_op_phys(locs[s + e].gp_register, MIR_RC_GP),
                       mir_op_mem_vreg(c->agg_base[a], MIR_VREG_NONE, 1,
                                       (int)(e * 8u)),
                       mir_op_none(), 8, 0, 0)) {
          return 0;
        }
      }
      continue;
    }
    if (locs[s].kind != BINARY_ARG_IN_GP_REGISTER) {
      continue;
    }
    BinaryGpRegister reg = locs[s].gp_register;
    if (c->float_bits_in_gp && c->float_bits_in_gp[s]) {
      MirOperand bits = mir_float_bits_operand(fn, g, ctx, map, &in->arguments[a]);
      if (bits.kind == MIR_OPK_NONE ||
          !mir_emit1(fn, MIR_MOV, mir_op_phys(reg, MIR_RC_GP), bits,
                     mir_op_none(), 8, 0, 0)) {
        return 0;
      }
      continue;
    }
    if (indirect_off[a] >= 0) {
      if (!mir_emit1(fn, MIR_LEA_OUTARG, mir_op_phys(reg, MIR_RC_GP),
                     mir_op_imm(indirect_off[a]), mir_op_none(), 8, 0, 0)) {
        return 0;
      }
      continue;
    }
    if (in->arguments[a].kind == IR_OPERAND_STRING) {
      MtlcType *spt = (call_callee && call_callee->kind == CG_SYM_FUNCTION &&
                       call_callee->data.function.parameter_types &&
                       a < call_callee->data.function.parameter_count)
                          ? call_callee->data.function.parameter_types[a]
                          : NULL;
      if (!mir_emit_string_literal_arg(fn, &in->arguments[a], spt,
                                       mir_op_phys(reg, MIR_RC_GP))) {
        return 0;
      }
      continue;
    }
    MirOperand arg = mir_call_arg_operand(fn, g, ctx, map, &in->arguments[a]);
    if (!mir_emit1(fn, MIR_MOV, mir_op_phys(reg, MIR_RC_GP), arg,
                   mir_op_none(), 8, 0, 0)) {
      return 0;
    }
  }
  return 1;
}

static int mir_marshal_xmm_args(const MirCallArgs *c) {
  MirFunction *fn = c->fn;
  CodeGenerator *g = c->g;
  BinaryFunctionContext *ctx = c->ctx;
  MirNameMap *map = c->map;
  const IRInstruction *in = c->in;
  const BinaryAbi *abi = c->abi;
  const CgSym *call_callee = c->call_callee;
  const BinaryArgLocation *locs = c->locs;
  const int *indirect_off = c->indirect_off;
  const int *arg_is_float = c->arg_is_float;
  (void)g;
  (void)ctx;
  (void)map;
  (void)abi;
  (void)call_callee;
  (void)indirect_off;
  (void)arg_is_float;
  for (size_t a = 0; a < in->argument_count; a++) {
    size_t s = c->first_slot[a];
    if (c->sysv[a].size > 0) {
      for (size_t e = 0; !c->sysv[a].in_memory &&
                         e < c->sysv[a].eightbyte_count; e++) {
        MirVregId t;
        if (locs[s + e].kind != BINARY_ARG_IN_XMM_REGISTER) {
          continue;
        }
        fn->has_xmm_arg_call = 1;
        t = mir_new_vreg(fn, MIR_RC_XMM, 8);
        if (t == MIR_VREG_NONE ||
            !mir_emit_fmov(fn, mir_op_vreg(t),
                           mir_op_mem_vreg(c->agg_base[a], MIR_VREG_NONE, 1,
                                           (int)(e * 8u)),
                           8) ||
            !mir_emit_fmov(fn,
                           mir_op_phys(locs[s + e].xmm_register, MIR_RC_XMM),
                           mir_op_vreg(t), 8)) {
          return 0;
        }
      }
      continue;
    }
    if (locs[s].kind != BINARY_ARG_IN_XMM_REGISTER) {
      continue;
    }
    fn->has_xmm_arg_call = 1;
    BinaryXmmRegister xreg = locs[s].xmm_register;
    MtlcType *pt = (call_callee && call_callee->kind == CG_SYM_FUNCTION &&
                call_callee->data.function.parameter_types && a < call_callee->data.function.parameter_count)
                   ? call_callee->data.function.parameter_types[a]
                   : NULL;
    int pfb = pt ? code_generator_binary_resolved_type_float_bits(pt)
                 : mir_untyped_float_bits(g, fn->ir_function,
                                          &in->arguments[a]);
    if (pfb != 32 && pfb != 64) {
      pfb = 64;
    }
    MirOperand val =
        coerce_float_operand(fn, g, ctx, map, &in->arguments[a], pfb / 8);
    if (val.kind == MIR_OPK_FIMM) {
      MirVregId t = mir_new_vreg(fn, MIR_RC_XMM, pfb / 8);
      if (t == MIR_VREG_NONE ||
          !mir_emit_fmov(fn, mir_op_vreg(t), val, pfb / 8)) {
        return 0;
      }
      val = mir_op_vreg(t);
    }
    if (!mir_emit_fmov(fn, mir_op_phys(xreg, MIR_RC_XMM), val, pfb / 8)) {
      return 0;
    }
  }
  return 1;
}

static int mir_copy_indirect_args(MirFunction *fn, CodeGenerator *g,
                                  BinaryFunctionContext *ctx,
                                  MirNameMap *map,
                                  const IRInstruction *in,
                                  int *indirect_off) {
  const CgSym *call_callee =
      g->ir_program ? code_generator_lookup_symbol(g, in->text) : NULL;
  const IRFunction *cirf =
      ctx && ctx->function_name
          ? code_generator_find_ir_function_binary(g, ctx->function_name)
          : NULL;
  int indirect_region = 0;
  for (size_t a = 0; a < in->argument_count; a++) {
    indirect_off[a] = -1;
    MtlcType *pt = (call_callee && call_callee->kind == CG_SYM_FUNCTION &&
                call_callee->data.function.parameter_types && a < call_callee->data.function.parameter_count)
                   ? call_callee->data.function.parameter_types[a]
                   : NULL;
    BinarySysvAggregate sysv_probe;
    if (!pt || code_generator_abi_classify(pt) != ABI_PASS_INDIRECT ||
        mir_call_sysv_arg_class(g, in, a, &sysv_probe)) {
      continue;
    }
    int sz = (int)code_generator_abi_type_size(pt);
    indirect_off[a] = indirect_region;
    indirect_region += (sz + 7) & ~7;
    MirVregId src_base = mir_emit_indirect_source_addr(
        fn, g, ctx, map, cirf, &in->arguments[a], sz);
    MirVregId dst_base = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (src_base == MIR_VREG_NONE || dst_base == MIR_VREG_NONE ||
        !mir_emit1(fn, MIR_LEA_OUTARG, mir_op_vreg(dst_base),
                   mir_op_imm(indirect_off[a]), mir_op_none(), 8, 0, 0) ||
        !mir_emit_struct_copy(fn, dst_base, src_base, sz)) {
      return 0;
    }
  }
  if (indirect_region > 0) {
    indirect_region = (indirect_region + 15) & ~15;
    if (indirect_region > fn->outgoing_indirect_bytes) {
      fn->outgoing_indirect_bytes = indirect_region;
    }
  }
  return 1;
}

static int mir_untyped_aggregate_arg_size(CodeGenerator *g,
                                          const IRFunction *irf,
                                          const IROperand *op) {
  int sz = mir_operand_struct_home_size(g, irf, op);
  if (sz > 0) {
    return sz;
  }
  if (op->kind == IR_OPERAND_SYMBOL && op->name) {
    const MtlcType *t = mir_local_or_param_type(g, irf, op->name, NULL);
    if (t && mir_name_is_indirect_param(g, irf, op->name)) {
      return (int)code_generator_abi_type_size(t);
    }
    if (mir_name_is_global_aggregate(g, irf, op->name)) {
      const CgSym *s = code_generator_lookup_symbol(g, op->name);
      return s && s->type ? (int)code_generator_abi_type_size(s->type) : 0;
    }
  }
  return 0;
}

static int mir_copy_untyped_aggregate_args(MirFunction *fn, CodeGenerator *g,
                                           BinaryFunctionContext *ctx,
                                           MirNameMap *map,
                                           const IRFunction *irf,
                                           const IRInstruction *in,
                                           int *indirect_off) {
  int indirect_region = 0;
  for (size_t a = 0; a < in->argument_count; a++) {
    int sz = mir_untyped_aggregate_arg_size(g, irf, &in->arguments[a]);
    MirVregId src_base;
    MirVregId dst_base;
    indirect_off[a] = -1;
    if (sz <= 0) {
      continue;
    }
    indirect_off[a] = indirect_region;
    indirect_region += (sz + 7) & ~7;
    src_base = mir_emit_indirect_source_addr(fn, g, ctx, map, irf,
                                             &in->arguments[a], sz);
    dst_base = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (src_base == MIR_VREG_NONE || dst_base == MIR_VREG_NONE ||
        !mir_emit1(fn, MIR_LEA_OUTARG, mir_op_vreg(dst_base),
                   mir_op_imm(indirect_off[a]), mir_op_none(), 8, 0, 0) ||
        !mir_emit_struct_copy(fn, dst_base, src_base, sz)) {
      return 0;
    }
  }
  if (indirect_region > 0) {
    indirect_region = (indirect_region + 15) & ~15;
    if (indirect_region > fn->outgoing_indirect_bytes) {
      fn->outgoing_indirect_bytes = indirect_region;
    }
  }
  return 1;
}

static int mir_emit_call_result(MirFunction *fn, CodeGenerator *g,
                                BinaryFunctionContext *ctx,
                                MirNameMap *map,
                                const IRInstruction *in,
                                int ret_indirect, int sysv_gp_return,
                                const BinarySysvAggregate *sysv_ret) {
  if (ret_indirect) {
    return 1;
  }
  if (sysv_gp_return) {
    MirVregId parts[2] = {MIR_VREG_NONE, MIR_VREG_NONE};
    int part_is_sse[2] = {0, 0};
    size_t e = 0;
    size_t ints = 0;
    size_t sses = 0;
    for (e = 0; e < sysv_ret->eightbyte_count; e++) {
      if (sysv_ret->classes[e] == BINARY_EIGHTBYTE_SSE) {
        BinaryXmmRegister x = sses++ == 0 ? BINARY_XMM0 : BINARY_XMM1;
        part_is_sse[e] = 1;
        parts[e] = mir_new_vreg(fn, MIR_RC_XMM, 8);
        if (parts[e] == MIR_VREG_NONE ||
            !mir_emit_fmov(fn, mir_op_vreg(parts[e]),
                           mir_op_phys(x, MIR_RC_XMM), 8)) {
          return 0;
        }
        continue;
      }
      {
        BinaryGpRegister r = ints++ == 0 ? BINARY_GP_RAX : BINARY_GP_RDX;
        parts[e] = mir_new_vreg(fn, MIR_RC_GP, 8);
        if (parts[e] == MIR_VREG_NONE ||
            !mir_emit1(fn, MIR_MOV, mir_op_vreg(parts[e]),
                       mir_op_phys(r, MIR_RC_GP), mir_op_none(), 8, 0, 0)) {
          return 0;
        }
      }
    }
    MirOperand dstsym = mir_value_operand(fn, g, ctx, map, &in->dest);
    if (dstsym.kind != MIR_OPK_VREG) {
      fn->has_error = 1;
      return 0;
    }
    fn->vregs[dstsym.vreg].address_taken = 1;
    {
      const IRFunction *dirf =
          ctx && ctx->function_name
              ? code_generator_find_ir_function_binary(g, ctx->function_name)
              : NULL;
      int hb = mir_operand_struct_home_size(g, dirf, &in->dest);
      int ret_home = (int)((sysv_ret->size + 7u) & ~(size_t)7);
      if (ret_home > hb) {
        hb = ret_home;
      }
      if (hb > 0 && fn->vregs[dstsym.vreg].home_bytes < hb) {
        fn->vregs[dstsym.vreg].home_bytes = hb;
      }
    }
    MirVregId addr = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (addr == MIR_VREG_NONE ||
        !mir_emit1(fn, MIR_LEA_LOCAL, mir_op_vreg(addr), dstsym,
                   mir_op_none(), 8, 0, 0)) {
      return 0;
    }
    for (e = 0; e < sysv_ret->eightbyte_count; e++) {
      MirOperand slot = mir_op_mem_vreg(addr, MIR_VREG_NONE, 1, (int)(e * 8u));
      if (part_is_sse[e]) {
        if (!mir_emit_fmov(fn, slot, mir_op_vreg(parts[e]), 8)) {
          return 0;
        }
        continue;
      }
      if (!mir_emit1(fn, MIR_MOV, slot, mir_op_vreg(parts[e]), mir_op_none(),
                     8, 0, 0)) {
        return 0;
      }
    }
    return 1;
  }
  if (in->dest.kind == IR_OPERAND_TEMP || in->dest.kind == IR_OPERAND_SYMBOL) {
    int rfb = code_generator_binary_operand_float_bits(g, ctx, &in->dest);
    MirOperand dst = mir_value_operand(fn, g, ctx, map, &in->dest);
    if (rfb) {
      return mir_emit_fmov(fn, dst, mir_op_phys(BINARY_XMM0, MIR_RC_XMM),
                           rfb / 8);
    }
    return mir_emit1(fn, MIR_MOV, dst,
                     mir_op_phys(BINARY_GP_RAX, MIR_RC_GP), mir_op_none(), 8,
                     0, 0);
  }
  return 1;
}

static int mir_call_return_classification(CodeGenerator *g,
                                          const IRInstruction *in,
                                          int *ret_indirect,
                                          BinarySysvAggregate *sysv_ret) {
  int sysv_gp_return = 0;
  {
    const CgSym *rc =
        g->ir_program ? code_generator_lookup_symbol(g, in->text) : NULL;
    const MtlcType *rret = (rc && rc->kind == CG_SYM_FUNCTION)
                     ? (rc->data.function.return_type ? rc->data.function.return_type
                                                      : rc->type)
                     : NULL;
    if (rret &&
        mir_call_sysv_returns_in_gp_registers(g, in->text, rret, sysv_ret) &&
        (in->dest.kind == IR_OPERAND_SYMBOL ||
         in->dest.kind == IR_OPERAND_TEMP)) {
      sysv_gp_return = 1;
    } else if (rret && code_generator_abi_classify(rret) == ABI_PASS_INDIRECT &&
        (in->dest.kind == IR_OPERAND_SYMBOL ||
         in->dest.kind == IR_OPERAND_TEMP)) {
      *ret_indirect = 1;
    }
  }
  return sysv_gp_return;
}

typedef struct {
  int arg_is_float[MIR_PARAM_SLOTS];
  int force_stack[MIR_PARAM_SLOTS];
  size_t stack_slots[MIR_PARAM_SLOTS];
  size_t first_slot[MIR_MAX_PARAMS];
  BinarySysvAggregate sysv[MIR_MAX_PARAMS];
  MirVregId agg_base[MIR_MAX_PARAMS];
  BinaryArgLocation locs[MIR_PARAM_SLOTS];
  int float_bits_in_gp[MIR_PARAM_SLOTS];
  size_t slot_count;
  int stack_bytes;
  int c_variadic;
  int xmm_used;
} MirCallLayout;

static int mir_call_declare_external(MirFunction *fn, CodeGenerator *g,
                                     const IRInstruction *in) {
  const char *link = NULL;

  if (code_generator_find_ir_function_binary(g, in->text)) {
    return 1;
  }
  link = code_generator_get_link_symbol_name(g, in->text);
  if (link && !code_generator_binary_declare_external_symbol(g, link)) {
    fn->has_error = 1;
    return 0;
  }
  return 1;
}

static int mir_call_argument_is_float(CodeGenerator *g, const IRFunction *irf,
                                      const IRInstruction *in, size_t a) {
  const CgSym *callee =
      g->ir_program ? code_generator_lookup_symbol(g, in->text) : NULL;
  MtlcType *pt = (callee && callee->kind == CG_SYM_FUNCTION &&
                  callee->data.function.parameter_types &&
                  a < callee->data.function.parameter_count)
                     ? callee->data.function.parameter_types[a]
                     : NULL;
  const IROperand *arg = &in->arguments[a];

  if (pt) {
    return code_generator_binary_resolved_type_float_bits(pt) != 0;
  }
  return mir_arg_float_bits(g, irf, arg) != 0 ||
         (arg->kind == IR_OPERAND_TEMP &&
          mir_temp_is_float(g, (IRFunction *)irf, arg->name, 0));
}

static MirOperand mir_float_bits_operand(MirFunction *fn, CodeGenerator *g,
                                         BinaryFunctionContext *ctx,
                                         MirNameMap *map,
                                         const IROperand *arg) {
  MirOperand val = coerce_float_operand(fn, g, ctx, map, arg, 8);
  MirVregId x = mir_new_vreg(fn, MIR_RC_XMM, 8);
  MirVregId bits = mir_new_vreg(fn, MIR_RC_GP, 8);
  if (val.kind == MIR_OPK_NONE || x == MIR_VREG_NONE || bits == MIR_VREG_NONE ||
      !mir_emit_fmov(fn, mir_op_vreg(x), val, 8) ||
      !mir_emit1(fn, MIR_MOVD_TO_GP, mir_op_vreg(bits), mir_op_vreg(x),
                 mir_op_none(), 8, 0, 0)) {
    fn->has_error = 1;
    return mir_op_none();
  }
  return mir_op_vreg(bits);
}

static int mir_call_plan_arguments(MirFunction *fn, CodeGenerator *g,
                                   const IRInstruction *in,
                                   const BinaryAbi *abi, int hidden,
                                   MirCallLayout *layout) {
  size_t ints = (size_t)hidden;
  size_t sses = 0;
  const CgSym *callee =
      g->ir_program ? code_generator_lookup_symbol(g, in->text) : NULL;
  int direct_variadic = callee && callee->kind == CG_SYM_FUNCTION &&
                        callee->data.function.is_c_variadic;
  int indirect_variadic = in->op == IR_OP_CALL_INDIRECT && in->c_variadic_fixed > 0;
  layout->c_variadic = direct_variadic || indirect_variadic;
  size_t fixed = direct_variadic     ? callee->data.function.parameter_count
                 : indirect_variadic ? (size_t)(in->c_variadic_fixed - 1)
                                     : (size_t)-1;
  layout->slot_count = (size_t)hidden;
  for (size_t a = 0; a < in->argument_count; a++) {
    size_t slot = layout->slot_count;
    layout->agg_base[a] = MIR_VREG_NONE;
    layout->first_slot[a] = slot;
    if (mir_call_sysv_arg_class(g, in, a, &layout->sysv[a])) {
      if (!layout->sysv[a].in_memory && abi->counts_classes_separately) {
        size_t need_int = 0;
        size_t need_sse = 0;
        for (size_t e = 0; e < layout->sysv[a].eightbyte_count; e++) {
          if (layout->sysv[a].classes[e] == BINARY_EIGHTBYTE_SSE) {
            need_sse++;
          } else {
            need_int++;
          }
        }
        if (ints + need_int <= abi->int_param_count &&
            sses + need_sse <= abi->float_param_count) {
          ints += need_int;
          sses += need_sse;
        } else {
          layout->sysv[a].in_memory = 1;
        }
      }
      if (layout->sysv[a].in_memory) {
        if (slot >= MIR_PARAM_SLOTS) {
          fn->has_error = 1;
          return 0;
        }
        layout->force_stack[slot] = 1;
        layout->stack_slots[slot] = (layout->sysv[a].size + 7u) / 8u;
        layout->slot_count = slot + 1;
        continue;
      }
      for (size_t e = 0; e < layout->sysv[a].eightbyte_count; e++) {
        if (layout->slot_count >= MIR_PARAM_SLOTS) {
          fn->has_error = 1;
          return 0;
        }
        layout->arg_is_float[layout->slot_count++] =
            layout->sysv[a].classes[e] == BINARY_EIGHTBYTE_SSE ? 1 : 0;
      }
      continue;
    }
    if (slot >= MIR_PARAM_SLOTS) {
      fn->has_error = 1;
      return 0;
    }
    layout->arg_is_float[slot] =
        mir_call_argument_is_float(g, fn->ir_function, in, a);
    if (layout->arg_is_float[slot] && a >= fixed &&
        !abi->counts_classes_separately) {
      layout->arg_is_float[slot] = 0;
      layout->float_bits_in_gp[slot] = 1;
    }
    if (layout->arg_is_float[slot]) {
      if (sses < abi->float_param_count) {
        sses++;
      }
    } else if (ints < abi->int_param_count) {
      ints++;
    }
    layout->slot_count = slot + 1;
  }
  if (layout->slot_count > 0 &&
      !code_generator_binary_compute_arg_layout_ex(
          abi, layout->arg_is_float, layout->force_stack, layout->stack_slots,
          layout->slot_count, layout->locs, &layout->stack_bytes)) {
    fn->has_error = 1;
    return 0;
  }
  for (size_t s = 0; s < layout->slot_count; s++) {
    if (layout->locs[s].kind == BINARY_ARG_IN_XMM_REGISTER) {
      layout->xmm_used++;
    }
  }
  if (layout->stack_bytes > fn->outgoing_stack_bytes) {
    fn->outgoing_stack_bytes = layout->stack_bytes;
  }
  return 1;
}

static MirVregId mir_emit_packed_value_addr(MirFunction *fn, CodeGenerator *g,
                                            BinaryFunctionContext *ctx,
                                            MirNameMap *map,
                                            const IROperand *op) {
  MirOperand v = mir_value_operand(fn, g, ctx, map, op);
  MirVregId home = mir_new_vreg(fn, MIR_RC_GP, 8);
  MirVregId base = mir_new_vreg(fn, MIR_RC_GP, 8);
  if (v.kind == MIR_OPK_NONE || home == MIR_VREG_NONE ||
      base == MIR_VREG_NONE) {
    fn->has_error = 1;
    return MIR_VREG_NONE;
  }
  fn->vregs[home].address_taken = 1;
  if (fn->vregs[home].home_bytes < 8) {
    fn->vregs[home].home_bytes = 8;
  }
  if (!mir_emit1(fn, MIR_MOV, mir_op_vreg(home), v, mir_op_none(), 8, 0, 0) ||
      !mir_emit1(fn, MIR_LEA_LOCAL, mir_op_vreg(base), mir_op_vreg(home),
                 mir_op_none(), 8, 0, 0)) {
    return MIR_VREG_NONE;
  }
  return base;
}

static int mir_call_aggregate_bases(MirFunction *fn, CodeGenerator *g,
                                    BinaryFunctionContext *ctx,
                                    MirNameMap *map, const IRInstruction *in,
                                    MirCallLayout *layout) {
  for (size_t a = 0; a < in->argument_count; a++) {
    if (layout->sysv[a].size == 0) {
      continue;
    }
    if (!mir_indirect_source_is_supported(g, fn->ir_function,
                                          &in->arguments[a]) &&
        mir_sysv_arg_is_packed_value(g, in, a)) {
      layout->agg_base[a] =
          mir_emit_packed_value_addr(fn, g, ctx, map, &in->arguments[a]);
    } else {
      layout->agg_base[a] = mir_emit_indirect_source_addr(
          fn, g, ctx, map, fn->ir_function, &in->arguments[a],
          (int)layout->sysv[a].size);
    }
    if (layout->agg_base[a] == MIR_VREG_NONE) {
      return 0;
    }
  }
  return 1;
}

static int mir_call_hidden_return_pointer(MirFunction *fn, CodeGenerator *g,
                                          BinaryFunctionContext *ctx,
                                          MirNameMap *map,
                                          const IRInstruction *in,
                                          const BinaryAbi *abi) {
  MirOperand dest = mir_value_operand(fn, g, ctx, map, &in->dest);
  const IRFunction *irf = mir_returning_ir_function(g, ctx);
  int home_bytes;

  if (dest.kind != MIR_OPK_VREG) {
    fn->has_error = 1;
    return 0;
  }
  fn->vregs[dest.vreg].address_taken = 1;
  home_bytes = mir_operand_struct_home_size(g, irf, &in->dest);
  if (home_bytes > 0 && fn->vregs[dest.vreg].home_bytes < home_bytes) {
    fn->vregs[dest.vreg].home_bytes = home_bytes;
  }
  return mir_emit1(fn, MIR_LEA_LOCAL,
                   mir_op_phys(abi->indirect_return_register, MIR_RC_GP), dest,
                   mir_op_none(), 8, 0, 0);
}

static MirOpcode mir_call_opcode(const IRInstruction *in, int ret_indirect) {
  if (in->argument_count != 3 || !in->text || ret_indirect) {
    return MIR_CALL;
  }
  if (strcmp(in->text, "memcpy") == 0) {
    return MIR_REP_MOVSB;
  }
  if (strcmp(in->text, "memset") == 0) {
    return MIR_REP_STOSB;
  }
  return MIR_CALL;
}

static void mir_call_mark_preserved(MirFunction *fn, const IRInstruction *in,
                                    MirOpcode call_op) {
  MirInst *call = &fn->insns[fn->insn_count - 1];

  call->cold_path = in->cold_path;
  if (call_op != MIR_CALL || !in->text) {
    return;
  }
  if (strcmp(in->text, "mettle_safety_check") == 0) {
    call->preserves_rax = 1;
    call->preserves_xmm = 1;
  } else if (strcmp(in->text, "mettle_safety_span") == 0) {
    call->preserves_xmm = 1;
  }
}

static int mir_emit_short_fill(MirFunction *fn, MirVregId base, long long value,
                               int size) {
  unsigned long long pattern =
      (unsigned long long)(value & 0xFF) * 0x0101010101010101ULL;
  MirVregId held = mir_new_vreg(fn, MIR_RC_GP, 8);
  if (held == MIR_VREG_NONE ||
      !mir_emit1(fn, MIR_MOV, mir_op_vreg(held), mir_op_imm((int64_t)pattern),
                 mir_op_none(), 8, 0, 0)) {
    return 0;
  }
  for (int k = 0; k < size;) {
    int rem = size - k;
    int w = rem >= 8 ? 8 : (rem >= 4 ? 4 : (rem >= 2 ? 2 : 1));
    if (!mir_emit1(fn, MIR_MOV, mir_op_mem_vreg(base, MIR_VREG_NONE, 1, k),
                   mir_op_vreg(held), mir_op_none(), w, 1, 0)) {
      return 0;
    }
    k += w;
  }
  return 1;
}

static const char *mir_new_copy_label(MirFunction *fn) {
  char name[128];
  char tag[METTLE_FUNCTION_JOB_TAG_SIZE];
  snprintf(name, sizeof(name), ".mcopy_%s", mettle_function_job_tag(tag));
  return (const char *)mir_function_own_aux(fn, mettle_strdup(name));
}

static int mir_emit_copy_load(MirFunction *fn, MirVregId *held, MirVregId base,
                              MirVregId index, int disp, int width) {
  *held = mir_new_vreg(fn, MIR_RC_GP, 8);
  return *held != MIR_VREG_NONE &&
         mir_emit1(fn, MIR_MOV, mir_op_vreg(*held),
                   mir_op_mem_vreg(base, index, 1, disp), mir_op_none(), width,
                   1, 0);
}

static int mir_emit_copy_store(MirFunction *fn, MirVregId held, MirVregId base,
                               MirVregId index, int disp, int width) {
  return mir_emit1(fn, MIR_MOV, mir_op_mem_vreg(base, index, 1, disp),
                   mir_op_vreg(held), mir_op_none(), width, 1, 0);
}

static int mir_emit_copy_pair(MirFunction *fn, MirVregId to, MirVregId from,
                              MirVregId count, int width, const char *end) {
  MirVregId front;
  MirVregId back;
  return mir_emit_copy_load(fn, &front, from, MIR_VREG_NONE, 0, width) &&
         mir_emit_copy_load(fn, &back, from, count, -width, width) &&
         mir_emit_copy_store(fn, front, to, MIR_VREG_NONE, 0, width) &&
         mir_emit_copy_store(fn, back, to, count, -width, width) &&
         mir_emit1(fn, MIR_JMP, mir_op_label(end), mir_op_none(), mir_op_none(),
                   8, 0, 0);
}

static int mir_emit_copy_16_to_32(MirFunction *fn, MirVregId to, MirVregId from,
                                  MirVregId count) {
  MirVregId q0, q1, q2, q3;
  return mir_emit_copy_load(fn, &q0, from, MIR_VREG_NONE, 0, 8) &&
         mir_emit_copy_load(fn, &q1, from, MIR_VREG_NONE, 8, 8) &&
         mir_emit_copy_load(fn, &q2, from, count, -16, 8) &&
         mir_emit_copy_load(fn, &q3, from, count, -8, 8) &&
         mir_emit_copy_store(fn, q0, to, MIR_VREG_NONE, 0, 8) &&
         mir_emit_copy_store(fn, q1, to, MIR_VREG_NONE, 8, 8) &&
         mir_emit_copy_store(fn, q2, to, count, -16, 8) &&
         mir_emit_copy_store(fn, q3, to, count, -8, 8);
}

static int mir_emit_copy_by_call(MirFunction *fn, const BinaryAbi *abi,
                                 MirVregId to, MirVregId from, MirVregId count) {
  return mir_emit1(fn, MIR_MOV,
                   mir_op_phys(abi->int_param_registers[0], MIR_RC_GP),
                   mir_op_vreg(to), mir_op_none(), 8, 0, 0) &&
         mir_emit1(fn, MIR_MOV,
                   mir_op_phys(abi->int_param_registers[1], MIR_RC_GP),
                   mir_op_vreg(from), mir_op_none(), 8, 0, 0) &&
         mir_emit1(fn, MIR_MOV,
                   mir_op_phys(abi->int_param_registers[2], MIR_RC_GP),
                   mir_op_vreg(count), mir_op_none(), 8, 0, 0) &&
         mir_emit1(fn, MIR_REP_MOVSB, mir_op_symbol("memcpy"), mir_op_none(),
                   mir_op_none(), 8, 0, 0);
}

static int mir_emit_runtime_sized_copy(MirFunction *fn, MirVregId to,
                                       MirVregId from, MirVregId count) {
  const BinaryAbi *abi = code_generator_binary_active_abi();
  const char *wide = mir_new_copy_label(fn);
  const char *huge = mir_new_copy_label(fn);
  const char *under8 = mir_new_copy_label(fn);
  const char *under4 = mir_new_copy_label(fn);
  const char *end = mir_new_copy_label(fn);
  MirVregId half = mir_new_vreg(fn, MIR_RC_GP, 8);
  MirVregId b0, b1, b2;

  if (!wide || !huge || !under8 || !under4 || !end || half == MIR_VREG_NONE ||
      !abi || abi->int_param_count < 3) {
    return 0;
  }
  return mir_emit1(fn, MIR_CMPBR, mir_op_label(wide), mir_op_vreg(count),
                   mir_op_imm(16), 8, 1, 0x87) &&
         mir_emit1(fn, MIR_CMPBR, mir_op_label(under8), mir_op_vreg(count),
                   mir_op_imm(8), 8, 1, 0x82) &&
         mir_emit_copy_pair(fn, to, from, count, 8, end) &&
         mir_emit1(fn, MIR_LABEL, mir_op_label(under8), mir_op_none(),
                   mir_op_none(), 8, 0, 0) &&
         mir_emit1(fn, MIR_CMPBR, mir_op_label(under4), mir_op_vreg(count),
                   mir_op_imm(4), 8, 1, 0x82) &&
         mir_emit_copy_pair(fn, to, from, count, 4, end) &&
         mir_emit1(fn, MIR_LABEL, mir_op_label(under4), mir_op_none(),
                   mir_op_none(), 8, 0, 0) &&
         mir_emit1(fn, MIR_CMPBR, mir_op_label(end), mir_op_vreg(count),
                   mir_op_imm(0), 8, 1, 0x84) &&
         mir_emit1(fn, MIR_SHR, mir_op_vreg(half), mir_op_vreg(count),
                   mir_op_imm(1), 8, 1, 0) &&
         mir_emit_copy_load(fn, &b0, from, MIR_VREG_NONE, 0, 1) &&
         mir_emit_copy_load(fn, &b1, from, half, 0, 1) &&
         mir_emit_copy_load(fn, &b2, from, count, -1, 1) &&
         mir_emit_copy_store(fn, b0, to, MIR_VREG_NONE, 0, 1) &&
         mir_emit_copy_store(fn, b1, to, half, 0, 1) &&
         mir_emit_copy_store(fn, b2, to, count, -1, 1) &&
         mir_emit1(fn, MIR_JMP, mir_op_label(end), mir_op_none(), mir_op_none(),
                   8, 0, 0) &&
         mir_emit1(fn, MIR_LABEL, mir_op_label(wide), mir_op_none(),
                   mir_op_none(), 8, 0, 0) &&
         mir_emit1(fn, MIR_CMPBR, mir_op_label(huge), mir_op_vreg(count),
                   mir_op_imm(32), 8, 1, 0x87) &&
         mir_emit_copy_16_to_32(fn, to, from, count) &&
         mir_emit1(fn, MIR_JMP, mir_op_label(end), mir_op_none(), mir_op_none(),
                   8, 0, 0) &&
         mir_emit1(fn, MIR_LABEL, mir_op_label(huge), mir_op_none(),
                   mir_op_none(), 8, 0, 0) &&
         mir_emit_copy_by_call(fn, abi, to, from, count) &&
         mir_emit1(fn, MIR_LABEL, mir_op_label(end), mir_op_none(),
                   mir_op_none(), 8, 0, 0);
}

static int mir_emit_copy_result(MirFunction *fn, CodeGenerator *g,
                                BinaryFunctionContext *ctx, MirNameMap *map,
                                const IRInstruction *in, MirOperand to) {
  MirOperand result;
  if (in->dest.kind == IR_OPERAND_NONE) {
    return 1;
  }
  result = mir_value_operand(fn, g, ctx, map, &in->dest);
  if (result.kind != MIR_OPK_VREG) {
    fn->has_error = 1;
    return 0;
  }
  return mir_emit1(fn, MIR_MOV, result, to, mir_op_none(), 8, 0, 0);
}

typedef enum {
  MIR_ATOMIC_CALL_NONE,
  MIR_ATOMIC_CALL_XCHG,
  MIR_ATOMIC_CALL_CAS,
  MIR_ATOMIC_CALL_INC,
  MIR_ATOMIC_CALL_DEC
} MirAtomicCall;

static MirAtomicCall mir_atomic_call_kind(CodeGenerator *g, const IRInstruction *in) {
  static const struct {
    const char *name;
    size_t arguments;
    MirAtomicCall kind;
  } calls[] = {
      {"mettle_atomic_exchange_i32", 2, MIR_ATOMIC_CALL_XCHG},
      {"mettle_atomic_compare_exchange_i32", 3, MIR_ATOMIC_CALL_CAS},
      {"mettle_atomic_inc_i32", 1, MIR_ATOMIC_CALL_INC},
      {"mettle_atomic_dec_i32", 1, MIR_ATOMIC_CALL_DEC},
  };
  if (!in->text || code_generator_find_ir_function_binary(g, in->text)) {
    return MIR_ATOMIC_CALL_NONE;
  }
  const char *link = code_generator_get_link_symbol_name(g, in->text);
  if (!link) {
    link = in->text;
  }
  for (size_t k = 0; k < sizeof(calls) / sizeof(calls[0]); k++) {
    if (in->argument_count == calls[k].arguments && strcmp(link, calls[k].name) == 0) {
      return calls[k].kind;
    }
  }
  return MIR_ATOMIC_CALL_NONE;
}

static MirVregId mir_atomic_vreg(MirFunction *fn, MirOperand value) {
  if (value.kind == MIR_OPK_VREG) {
    return value.vreg;
  }
  MirVregId v = mir_new_vreg(fn, MIR_RC_GP, 8);
  if (v == MIR_VREG_NONE ||
      !mir_emit1(fn, MIR_MOV, mir_op_vreg(v), value, mir_op_none(), 8, 0, 0)) {
    return MIR_VREG_NONE;
  }
  return v;
}

static int mir_emit_atomic(MirFunction *fn, MirOpcode op, MirVregId dst, MirVregId at,
                           MirOperand swap) {
  if (!mir_emit1(fn, op, mir_op_vreg(dst), mir_op_vreg(at), swap, 4, 0, 0)) {
    return 0;
  }
  fn->insns[fn->insn_count - 1].order = MIR_ORDER_SEQ_CST;
  return 1;
}

static int mir_lower_atomic_call(MirFunction *fn, CodeGenerator *g, BinaryFunctionContext *ctx,
                                 MirNameMap *map, const IRInstruction *in,
                                 MirAtomicCall kind) {
  MirVregId at = mir_atomic_vreg(fn, mir_value_operand(fn, g, ctx, map, &in->arguments[0]));
  MirVregId old = mir_new_vreg(fn, MIR_RC_GP, 8);
  if (at == MIR_VREG_NONE || old == MIR_VREG_NONE) {
    return 0;
  }
  if (kind == MIR_ATOMIC_CALL_CAS) {
    MirVregId swap =
        mir_atomic_vreg(fn, mir_value_operand(fn, g, ctx, map, &in->arguments[1]));
    MirOperand expect = mir_value_operand(fn, g, ctx, map, &in->arguments[2]);
    return swap != MIR_VREG_NONE &&
           mir_emit1(fn, MIR_MOV, mir_op_vreg(old), expect, mir_op_none(), 8, 0, 0) &&
           mir_emit_atomic(fn, MIR_ATOMIC_CAS, old, at, mir_op_vreg(swap)) &&
           mir_emit_copy_result(fn, g, ctx, map, in, mir_op_vreg(old));
  }
  if (kind == MIR_ATOMIC_CALL_XCHG) {
    MirOperand value = mir_value_operand(fn, g, ctx, map, &in->arguments[1]);
    return mir_emit1(fn, MIR_MOV, mir_op_vreg(old), value, mir_op_none(), 8, 0, 0) &&
           mir_emit_atomic(fn, MIR_ATOMIC_XCHG, old, at, mir_op_none()) &&
           mir_emit_copy_result(fn, g, ctx, map, in, mir_op_vreg(old));
  }
  long long step = kind == MIR_ATOMIC_CALL_INC ? 1 : -1;
  MirVregId now = mir_new_vreg(fn, MIR_RC_GP, 8);
  return now != MIR_VREG_NONE &&
         mir_emit1(fn, MIR_MOV, mir_op_vreg(old), mir_op_imm(step), mir_op_none(), 8, 0, 0) &&
         mir_emit_atomic(fn, MIR_ATOMIC_XADD, old, at, mir_op_none()) &&
         mir_emit1(fn, MIR_ADD, mir_op_vreg(now), mir_op_vreg(old), mir_op_imm(step), 4, 0, 0) &&
         mir_emit_copy_result(fn, g, ctx, map, in, mir_op_vreg(now));
}

static int mir_lower_call(MirFunction *fn, CodeGenerator *g,
                          BinaryFunctionContext *ctx, MirNameMap *map,
                          const IRInstruction *in,
                          const MirGlobalWriteback *wb, int *handled) {
  const BinaryAbi *abi = NULL;
  BinarySysvAggregate sysv_ret = {0};
  MirCallLayout layout;
  MirCallArgs args;
  int indirect_off[MIR_MAX_PARAMS] = {0};
  int ret_indirect = 0;
  int sysv_gp_return = 0;
  int hidden = 0;
  MirOpcode call_op;

  (void)wb;
  memset(&layout, 0, sizeof(layout));
  *handled = in->op == IR_OP_CALL;
  if (!*handled) {
    return 0;
  }
  if (mir_call_is_runtime_trap(in)) {
    return mir_lower_runtime_trap(fn, g, ctx, map, in);
  }
  if (mir_call_is_runtime_hook(in)) {
    return mir_lower_runtime_hook(fn, g, ctx, map, in);
  }
  if (mir_call_is_syscall(in)) {
    return mir_lower_syscall(fn, g, ctx, map, in);
  }
  if (in->text && !strcmp(in->text, "memset") && in->argument_count == 3 &&
      in->arguments[1].kind == IR_OPERAND_INT &&
      in->arguments[2].kind == IR_OPERAND_INT &&
      in->arguments[2].int_value > 0 &&
      in->arguments[2].int_value <= MIR_STRUCT_COPY_UNROLL_MAX) {
    MirOperand to = mir_value_operand(fn, g, ctx, map, &in->arguments[0]);
    if (to.kind == MIR_OPK_VREG) {
      return mir_emit_short_fill(fn, to.vreg, in->arguments[1].int_value,
                                 (int)in->arguments[2].int_value) &&
             mir_emit_copy_result(fn, g, ctx, map, in, to);
    }
  }
  if (in->text && !strcmp(in->text, "memcpy") && in->argument_count == 3 &&
      (in->arguments[2].kind == IR_OPERAND_TEMP ||
       in->arguments[2].kind == IR_OPERAND_SYMBOL)) {
    MirOperand to = mir_value_operand(fn, g, ctx, map, &in->arguments[0]);
    MirOperand from = mir_value_operand(fn, g, ctx, map, &in->arguments[1]);
    MirOperand count = mir_value_operand(fn, g, ctx, map, &in->arguments[2]);
    if (to.kind == MIR_OPK_VREG && from.kind == MIR_OPK_VREG &&
        count.kind == MIR_OPK_VREG) {
      return mir_emit_runtime_sized_copy(fn, to.vreg, from.vreg, count.vreg) &&
             mir_emit_copy_result(fn, g, ctx, map, in, to);
    }
  }
  MirAtomicCall atomic = mir_atomic_call_kind(g, in);
  if (atomic != MIR_ATOMIC_CALL_NONE) {
    return mir_lower_atomic_call(fn, g, ctx, map, in, atomic);
  }
  if (!mir_call_declare_external(fn, g, in)) {
    return 0;
  }

  abi = code_generator_binary_active_abi();
  sysv_gp_return = mir_call_return_classification(g, in, &ret_indirect,
                                                  &sysv_ret);
  hidden = ret_indirect ? 1 : 0;
  if (!mir_call_plan_arguments(fn, g, in, abi, hidden, &layout) ||
      !mir_call_aggregate_bases(fn, g, ctx, map, in, &layout) ||
      !mir_copy_indirect_args(fn, g, ctx, map, in, indirect_off)) {
    return 0;
  }

  args.fn = fn;
  args.g = g;
  args.ctx = ctx;
  args.map = map;
  args.in = in;
  args.abi = abi;
  args.call_callee =
      g->ir_program ? code_generator_lookup_symbol(g, in->text) : NULL;
  args.locs = layout.locs;
  args.indirect_off = indirect_off;
  args.arg_is_float = layout.arg_is_float;
  args.hidden = hidden;
  args.first_slot = layout.first_slot;
  args.sysv = layout.sysv;
  args.agg_base = layout.agg_base;
  args.float_bits_in_gp = layout.float_bits_in_gp;
  if (!mir_marshal_stack_args(&args) || !mir_marshal_gp_args(&args) ||
      !mir_marshal_xmm_args(&args)) {
    return 0;
  }
  if (ret_indirect &&
      !mir_call_hidden_return_pointer(fn, g, ctx, map, in, abi)) {
    return 0;
  }
  if (layout.c_variadic && abi->counts_classes_separately &&
      !mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RAX, MIR_RC_GP),
                 mir_op_imm(layout.xmm_used), mir_op_none(), 8, 0, 0)) {
    return 0;
  }

  call_op = mir_call_opcode(in, ret_indirect);
  if (!mir_emit1(fn, call_op, mir_op_symbol(in->text), mir_op_none(),
                 mir_op_none(), 8, 0, 0)) {
    return 0;
  }
  mir_call_mark_preserved(fn, in, call_op);
  return mir_emit_call_result(fn, g, ctx, map, in, ret_indirect,
                              sysv_gp_return, &sysv_ret);
}

static int mir_untyped_float_bits(CodeGenerator *g, const IRFunction *irf,
                                  const IROperand *op) {
  int bits = mir_arg_float_bits(g, irf, op);
  return (bits == 32 || bits == 64) ? bits : 64;
}

static MtlcType *mir_indirect_param_type(const MtlcType *ft, size_t a) {
  return ft && ft->fn_param_types && a < ft->fn_param_count ? ft->fn_param_types[a] : NULL;
}

static int mir_marshal_indirect_stack(MirFunction *fn, CodeGenerator *g,
                             BinaryFunctionContext *ctx, MirNameMap *map,
                             const IRInstruction *in, const MtlcType *ft,
                             const BinaryAbi *abi,
                             const BinaryArgLocation *locs,
                             const int *arg_is_float,
                             const int *indirect_off) {
  const IRFunction *irf =
      ctx && ctx->function_name
          ? code_generator_find_ir_function_binary(g, ctx->function_name)
          : NULL;
  for (size_t a = 0; a < in->argument_count; a++) {
    if (locs[a].kind != BINARY_ARG_ON_STACK) {
      continue;
    }
    int slot = abi->shadow_space_size + locs[a].stack_offset;
    if (arg_is_float[a]) {
      MtlcType *fpt = mir_indirect_param_type(ft, a);
      int pfb = fpt ? code_generator_binary_resolved_type_float_bits(fpt)
                    : mir_untyped_float_bits(g, irf, &in->arguments[a]);
      if (pfb != 32 && pfb != 64) {
        pfb = 64;
      }
      if (!mir_emit_float_stack_arg(fn, g, ctx, map, &in->arguments[a], pfb,
                                    slot)) {
        return 0;
      }
      continue;
    }
    MirOperand val;
    if (indirect_off && indirect_off[a] >= 0) {
      MirVregId t = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (t == MIR_VREG_NONE ||
          !mir_emit1(fn, MIR_LEA_OUTARG, mir_op_vreg(t),
                     mir_op_imm(indirect_off[a]), mir_op_none(), 8, 0, 0)) {
        return 0;
      }
      val = mir_op_vreg(t);
    } else if (in->arguments[a].kind == IR_OPERAND_STRING) {
      const char *s = in->arguments[a].name ? in->arguments[a].name : "";
      MirVregId t = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (t == MIR_VREG_NONE ||
          !mir_emit1(fn, MIR_LEA_CSTR, mir_op_vreg(t), mir_op_symbol(s),
                     mir_op_none(), 8, 0, 0)) {
        return 0;
      }
      val = mir_op_vreg(t);
    } else {
      val = mir_value_operand(fn, g, ctx, map, &in->arguments[a]);
    }
    if (!mir_emit1(fn, MIR_STORE_OUTARG, mir_op_none(), val,
                   mir_op_imm(slot), 8, 0, 0)) {
      return 0;
    }
  }
  return 1;
}

static int mir_marshal_indirect_gp(MirFunction *fn, CodeGenerator *g,
                             BinaryFunctionContext *ctx, MirNameMap *map,
                             const IRInstruction *in, const MtlcType *ft,
                             const BinaryAbi *abi,
                             const BinaryArgLocation *locs,
                             const int *float_bits_in_gp,
                             const int *indirect_off) {
  (void)ft;
  (void)abi;
  for (size_t a = 0; a < in->argument_count; a++) {
    if (locs[a].kind != BINARY_ARG_IN_GP_REGISTER) {
      continue;
    }
    BinaryGpRegister reg = locs[a].gp_register;
    if (indirect_off && indirect_off[a] >= 0) {
      if (!mir_emit1(fn, MIR_LEA_OUTARG, mir_op_phys(reg, MIR_RC_GP),
                     mir_op_imm(indirect_off[a]), mir_op_none(), 8, 0, 0)) {
        return 0;
      }
      continue;
    }
    if (in->arguments[a].kind == IR_OPERAND_STRING) {
      const char *s = in->arguments[a].name ? in->arguments[a].name : "";
      if (!mir_emit1(fn, MIR_LEA_CSTR, mir_op_phys(reg, MIR_RC_GP),
                     mir_op_symbol(s), mir_op_none(), 8, 0, 0)) {
        return 0;
      }
      continue;
    }
    MirOperand arg = float_bits_in_gp[a]
                         ? mir_float_bits_operand(fn, g, ctx, map, &in->arguments[a])
                         : mir_call_arg_operand(fn, g, ctx, map, &in->arguments[a]);
    if (arg.kind == MIR_OPK_NONE ||
        !mir_emit1(fn, MIR_MOV, mir_op_phys(reg, MIR_RC_GP), arg,
                   mir_op_none(), 8, 0, 0)) {
      return 0;
    }
  }
  return 1;
}

static int mir_marshal_indirect_xmm(MirFunction *fn, CodeGenerator *g,
                             BinaryFunctionContext *ctx, MirNameMap *map,
                             const IRInstruction *in, const MtlcType *ft,
                             const BinaryAbi *abi,
                             const BinaryArgLocation *locs,
                             const int *arg_is_float,
                             const int *indirect_off) {
  const IRFunction *irf =
      ctx && ctx->function_name
          ? code_generator_find_ir_function_binary(g, ctx->function_name)
          : NULL;
  (void)arg_is_float;
  (void)abi;
  (void)indirect_off;
  for (size_t a = 0; a < in->argument_count; a++) {
    if (locs[a].kind != BINARY_ARG_IN_XMM_REGISTER) {
      continue;
    }
    fn->has_xmm_arg_call = 1;
    BinaryXmmRegister xreg = locs[a].xmm_register;
    MtlcType *pt = mir_indirect_param_type(ft, a);
    int pfb = pt ? code_generator_binary_resolved_type_float_bits(pt)
                 : mir_untyped_float_bits(g, irf, &in->arguments[a]);
    if (pfb != 32 && pfb != 64) {
      pfb = 64;
    }
    MirOperand val =
        coerce_float_operand(fn, g, ctx, map, &in->arguments[a], pfb / 8);
    if (val.kind == MIR_OPK_FIMM) {
      MirVregId t = mir_new_vreg(fn, MIR_RC_XMM, pfb / 8);
      if (t == MIR_VREG_NONE ||
          !mir_emit_fmov(fn, mir_op_vreg(t), val, pfb / 8)) {
        return 0;
      }
      val = mir_op_vreg(t);
    }
    if (!mir_emit_fmov(fn, mir_op_phys(xreg, MIR_RC_XMM), val, pfb / 8)) {
      return 0;
    }
  }
  return 1;
}

static int mir_indirect_plan_arguments(MirFunction *fn, CodeGenerator *g,
                                       const IRFunction *irf,
                                       const IRInstruction *in, const MtlcType *ft,
                                       const BinaryAbi *abi, int *arg_is_float,
                                       int *variadic_gp, int *indirect_off,
                                       BinaryArgLocation *locs) {
  int stack_bytes = 0;
  size_t fixed = in->c_variadic_fixed > 0 ? (size_t)(in->c_variadic_fixed - 1) : (size_t)-1;

  for (size_t a = 0; a < in->argument_count; a++) {
    MtlcType *pt = mir_indirect_param_type(ft, a);
    const IROperand *arg = &in->arguments[a];
    indirect_off[a] = -1;
    variadic_gp[a] = 0;
    arg_is_float[a] =
        pt ? code_generator_binary_resolved_type_float_bits(pt) != 0
           : (mir_arg_float_bits(g, irf, arg) != 0 ||
              (arg->kind == IR_OPERAND_TEMP &&
               mir_temp_is_float(g, (IRFunction *)irf, arg->name, 0)));
    if (arg_is_float[a] && a >= fixed && !abi->counts_classes_separately) {
      arg_is_float[a] = 0;
      variadic_gp[a] = 1;
    }
  }
  if (in->argument_count > 0 &&
      !code_generator_binary_compute_arg_layout(abi, arg_is_float,
                                                in->argument_count, locs,
                                                &stack_bytes)) {
    fn->has_error = 1;
    return 0;
  }
  if (stack_bytes > fn->outgoing_stack_bytes) {
    fn->outgoing_stack_bytes = stack_bytes;
  }
  return 1;
}

static int mir_indirect_copy_struct_result(MirFunction *fn, CodeGenerator *g,
                                           BinaryFunctionContext *ctx,
                                           MirNameMap *map,
                                           const IRFunction *irf,
                                           const IRInstruction *in,
                                           int home_bytes) {
  MirVregId returned = mir_new_vreg(fn, MIR_RC_GP, 8);
  MirVregId home = mir_new_vreg(fn, MIR_RC_GP, 8);
  MirOperand dest = mir_value_operand(fn, g, ctx, map, &in->dest);

  (void)irf;
  if (returned == MIR_VREG_NONE || home == MIR_VREG_NONE ||
      dest.kind != MIR_OPK_VREG) {
    fn->has_error = 1;
    return 0;
  }
  fn->vregs[dest.vreg].address_taken = 1;
  if (fn->vregs[dest.vreg].home_bytes < home_bytes) {
    fn->vregs[dest.vreg].home_bytes = home_bytes;
  }
  return mir_emit1(fn, MIR_MOV, mir_op_vreg(returned),
                   mir_op_phys(BINARY_GP_RAX, MIR_RC_GP), mir_op_none(), 8, 0,
                   0) &&
         mir_emit1(fn, MIR_LEA_LOCAL, mir_op_vreg(home), dest, mir_op_none(),
                   8, 0, 0) &&
         mir_emit_struct_copy(fn, home, returned, home_bytes);
}

static int mir_indirect_scalar_result(MirFunction *fn, CodeGenerator *g,
                                      BinaryFunctionContext *ctx,
                                      MirNameMap *map, const IRInstruction *in,
                                      const MtlcType *ft) {
  int float_bits = code_generator_binary_resolved_type_float_bits(
      ft ? ft->fn_return_type : in->value_type);
  MirOperand dst;

  if (float_bits && ir_operand_is_temp(&in->dest) &&
      !code_generator_binary_mark_float_symbol(ctx, in->dest.name,
                                               float_bits)) {
    fn->has_error = 1;
    return 0;
  }
  dst = mir_value_operand(fn, g, ctx, map, &in->dest);
  if (float_bits) {
    return mir_emit_fmov(fn, dst, mir_op_phys(BINARY_XMM0, MIR_RC_XMM),
                         float_bits / 8);
  }
  return mir_emit1(fn, MIR_MOV, dst, mir_op_phys(BINARY_GP_RAX, MIR_RC_GP),
                   mir_op_none(), 8, 0, 0);
}

static int mir_indirect_variadic_count(MirFunction *fn, const IRInstruction *in,
                                       const BinaryAbi *abi,
                                       const BinaryArgLocation *locs) {
  if (in->c_variadic_fixed <= 0 || !abi->counts_classes_separately) {
    return 1;
  }
  int xmm_used = 0;
  for (size_t a = 0; a < in->argument_count; a++) {
    xmm_used += locs[a].kind == BINARY_ARG_IN_XMM_REGISTER;
  }
  return mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RAX, MIR_RC_GP),
                   mir_op_imm(xmm_used), mir_op_none(), 8, 0, 0);
}

static int mir_lower_call_indirect(MirFunction *fn, CodeGenerator *g,
                                   BinaryFunctionContext *ctx,
                                   MirNameMap *map, const IRInstruction *in,
                                   const MirGlobalWriteback *wb,
                                   int *handled) {
  const IRFunction *irf = mir_returning_ir_function(g, ctx);
  const BinaryAbi *abi = code_generator_binary_active_abi();
  int arg_is_float[MIR_MAX_PARAMS] = {0};
  int variadic_gp[MIR_MAX_PARAMS] = {0};
  int float_value[MIR_MAX_PARAMS] = {0};
  int indirect_off[MIR_MAX_PARAMS];
  BinaryArgLocation locs[MIR_MAX_PARAMS];
  MirOperand callee;
  const MtlcType *ft = NULL;
  int dest_is_value = in->dest.kind == IR_OPERAND_TEMP ||
                      in->dest.kind == IR_OPERAND_SYMBOL;
  int home_bytes;

  (void)wb;
  *handled = in->op == IR_OP_CALL_INDIRECT;
  if (!*handled) {
    return 0;
  }
  ft = mir_indirect_call_type(g, irf, in);
  if (ft && mir_indirect_call_uses_own_types(ft, in)) {
    ft = NULL;
  }
  if (!ft && in->lhs.kind != IR_OPERAND_TEMP &&
      in->lhs.kind != IR_OPERAND_SYMBOL) {
    fn->has_error = 1;
    return 0;
  }
  if (!mir_indirect_plan_arguments(fn, g, irf, in, ft, abi, arg_is_float,
                                   variadic_gp, indirect_off, locs)) {
    return 0;
  }
  for (size_t a = 0; a < in->argument_count; a++) {
    float_value[a] = arg_is_float[a] || variadic_gp[a];
  }
  if (!ft && !mir_copy_untyped_aggregate_args(fn, g, ctx, map, irf, in,
                                              indirect_off)) {
    return 0;
  }
  callee = mir_value_operand(fn, g, ctx, map, &in->lhs);
  if (!mir_marshal_indirect_stack(fn, g, ctx, map, in, ft, abi, locs,
                                  float_value, indirect_off) ||
      !mir_marshal_indirect_gp(fn, g, ctx, map, in, ft, abi, locs,
                               variadic_gp, indirect_off) ||
      !mir_marshal_indirect_xmm(fn, g, ctx, map, in, ft, abi, locs,
                                arg_is_float, indirect_off) ||
      !mir_indirect_variadic_count(fn, in, abi, locs) ||
      !mir_emit1(fn, MIR_CALL_INDIRECT, mir_op_none(), callee, mir_op_none(),
                 8, 0, 0)) {
    return 0;
  }
  home_bytes = dest_is_value
                   ? mir_operand_struct_home_size(g, irf, &in->dest)
                   : 0;
  if (!ft && home_bytes > 0) {
    return mir_indirect_copy_struct_result(fn, g, ctx, map, irf, in,
                                           home_bytes);
  }
  if (dest_is_value) {
    return mir_indirect_scalar_result(fn, g, ctx, map, in, ft);
  }
  return 1;
}

static int mir_lower_slp_mac(MirFunction *fn, CodeGenerator *g,
                        BinaryFunctionContext *ctx, MirNameMap *map,
                        const IRInstruction *in,
                        const MirGlobalWriteback *wb, int *handled) {
  (void)g;
  (void)ctx;
  (void)map;
  (void)wb;
  *handled = 1;
  switch (in->op) {
  case IR_OP_SIMD_SLP_MAC_I8:
  case IR_OP_SIMD_SLP_MAC_I32: {
    long long K = in->arguments[0].int_value;
    int is_i8 = (in->op == IR_OP_SIMD_SLP_MAC_I8);
    const int elem[3] = {is_i8 ? 1 : 4, is_i8 ? 1 : 4, 4};
    const IROperand *bases[3] = {&in->lhs, &in->rhs, &in->dest};
    const int off_arg[3] = {2, 3, 5};
    MirVregId ptr_vreg[3];
    for (int p = 0; p < 3; p++) {
      MirOperand base = mir_value_operand(fn, g, ctx, map, bases[p]);
      MirOperand off = mir_value_operand(fn, g, ctx, map, &in->arguments[off_arg[p]]);
      if (base.kind != MIR_OPK_VREG) {
        fn->has_error = 1;
        return 0;
      }
      ptr_vreg[p] = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (ptr_vreg[p] == MIR_VREG_NONE) {
        return 0;
      }
      MirOperand mem;
      if (off.kind == MIR_OPK_IMM) {
        mem = mir_op_mem_vreg(base.vreg, MIR_VREG_NONE, 0,
                              (int)(off.imm * elem[p]));
      } else if (off.kind == MIR_OPK_VREG) {
        mem = mir_op_mem_vreg(base.vreg, off.vreg, elem[p], 0);
      } else {
        fn->has_error = 1;
        return 0;
      }
      if (!mir_emit1(fn, MIR_LEA, mir_op_vreg(ptr_vreg[p]), mem, mir_op_none(),
                     8, 0, 0)) {
        return 0;
      }
    }
    int stride_elem = elem[1];
    MirOperand stride = mir_value_operand(fn, g, ctx, map, &in->arguments[4]);
    MirVregId stride_vreg = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (stride_vreg == MIR_VREG_NONE) {
      return 0;
    }
    if (stride.kind == MIR_OPK_IMM) {
      if (!mir_emit1(fn, MIR_MOV, mir_op_vreg(stride_vreg),
                     mir_op_imm(stride.imm * stride_elem), mir_op_none(), 8, 0,
                     0)) {
        return 0;
      }
    } else if (stride.kind == MIR_OPK_VREG && stride_elem == 4) {
      if (!mir_emit1(fn, MIR_SHL, mir_op_vreg(stride_vreg), stride,
                     mir_op_imm(2), 8, 0, 0)) {
        return 0;
      }
    } else if (stride.kind == MIR_OPK_VREG) {
      if (!mir_emit1(fn, MIR_MOV, mir_op_vreg(stride_vreg), stride,
                     mir_op_none(), 8, 0, 0)) {
        return 0;
      }
    } else {
      fn->has_error = 1;
      return 0;
    }
    MirOperand cnt = mir_value_operand(fn, g, ctx, map, &in->arguments[1]);
    MirVregId cnt_vreg = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (cnt_vreg == MIR_VREG_NONE ||
        !mir_emit1(fn, MIR_MOV, mir_op_vreg(cnt_vreg), cnt, mir_op_none(), 8, 0,
                   0)) {
      return 0;
    }
    if (!mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RCX, MIR_RC_GP),
                   mir_op_vreg(ptr_vreg[0]), mir_op_none(), 8, 0, 0) ||
        !mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RDX, MIR_RC_GP),
                   mir_op_vreg(ptr_vreg[1]), mir_op_none(), 8, 0, 0) ||
        !mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_R8, MIR_RC_GP),
                   mir_op_vreg(ptr_vreg[2]), mir_op_none(), 8, 0, 0) ||
        !mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_R9, MIR_RC_GP),
                   mir_op_vreg(cnt_vreg), mir_op_none(), 8, 0, 0) ||
        !mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RAX, MIR_RC_GP),
                   mir_op_vreg(stride_vreg), mir_op_none(), 8, 0, 0)) {
      return 0;
    }
    return mir_emit1(fn, MIR_SIMD_SLP_MAC, mir_op_imm(K), mir_op_none(),
                     mir_op_none(), elem[1], 0, 0);
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int mir_fill_counted_writeback(MirFunction *fn, CodeGenerator *g,
                                      BinaryFunctionContext *ctx,
                                      MirNameMap *map,
                                      const IRInstruction *in,
                                      MirOperand cnt, MirOperand m0_start,
                                      int m0_start_zero) {
    MirOperand iv = mir_value_operand(fn, g, ctx, map, &in->dest);
    MirVregId mask = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (mask == MIR_VREG_NONE ||
        !mir_emit1(fn, MIR_SAR, mir_op_vreg(mask), cnt, mir_op_imm(63), 8, 0,
                   0) ||
        !mir_emit1(fn, MIR_NOT, mir_op_vreg(mask), mir_op_vreg(mask),
                   mir_op_none(), 8, 0, 0)) {
      return 0;
    }
    if (m0_start_zero) {
      if (!mir_emit1(fn, MIR_AND, iv, cnt, mir_op_vreg(mask), 8, 0, 0)) {
        return 0;
      }
    } else {
      MirVregId w = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (w == MIR_VREG_NONE ||
          !mir_emit1(fn, MIR_AND, mir_op_vreg(w), cnt, mir_op_vreg(mask), 8,
                     0, 0) ||
          !mir_emit1(fn, MIR_ADD, iv, mir_op_vreg(w), m0_start, 8, 0, 0)) {
        return 0;
      }
    }
  return 1;
}

static int mir_fill_offset_writeback(MirFunction *fn, CodeGenerator *g,
                                     BinaryFunctionContext *ctx,
                                     MirNameMap *map,
                                     const IRInstruction *in,
                                     MirOperand cnt, MirOperand m2_start,
                                     int m2_start_zero, long long size) {
    MirOperand iv = mir_value_operand(fn, g, ctx, map, &in->dest);
    MirOperand walked = cnt;
    if (size > 1) {
      MirVregId w1 = mir_new_vreg(fn, MIR_RC_GP, 8);
      MirVregId w2 = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (w1 == MIR_VREG_NONE || w2 == MIR_VREG_NONE ||
          !mir_emit1(fn, MIR_ADD, mir_op_vreg(w1), cnt, mir_op_imm(size - 1),
                     8, 0, 0) ||
          !mir_emit1(fn, MIR_AND, mir_op_vreg(w2), mir_op_vreg(w1),
                     mir_op_imm(-size), 8, 0, 0)) {
        return 0;
      }
      walked = mir_op_vreg(w2);
    }
    MirVregId mask = mir_new_vreg(fn, MIR_RC_GP, 8);
    MirVregId wm = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (mask == MIR_VREG_NONE || wm == MIR_VREG_NONE ||
        !mir_emit1(fn, MIR_SAR, mir_op_vreg(mask), cnt, mir_op_imm(63), 8, 0,
                   0) ||
        !mir_emit1(fn, MIR_NOT, mir_op_vreg(mask), mir_op_vreg(mask),
                   mir_op_none(), 8, 0, 0) ||
        !mir_emit1(fn, MIR_AND, mir_op_vreg(wm), walked, mir_op_vreg(mask), 8,
                   0, 0)) {
      return 0;
    }
    if (m2_start_zero) {
      if (!mir_emit1(fn, MIR_MOV, iv, mir_op_vreg(wm), mir_op_none(), 8, 0,
                     0)) {
        return 0;
      }
    } else if (!mir_emit1(fn, MIR_ADD, iv, mir_op_vreg(wm), m2_start, 8, 0,
                          0)) {
      return 0;
    }
  return 1;
}

static int mir_fill_fold_counted(MirFunction *fn, CodeGenerator *g,
                                 BinaryFunctionContext *ctx, MirNameMap *map,
                                 const IRInstruction *in, MirOperand *base_io,
                                 MirOperand *cnt_io, MirOperand *m0_start_io,
                                 int *m0_start_zero_io, long long size) {
  MirOperand base = *base_io;
  MirOperand cnt = *cnt_io;
  MirOperand m0_start = *m0_start_io;
  int m0_start_zero = *m0_start_zero_io;
  m0_start_zero = (in->arguments[3].kind == IR_OPERAND_INT &&
                   in->arguments[3].int_value == 0);
  int m0_off_zero = (in->arguments[4].kind == IR_OPERAND_INT &&
                     in->arguments[4].int_value == 0);
  if (!m0_start_zero) {
    int m0_wide = in->argument_count > 5 &&
                  in->arguments[5].kind == IR_OPERAND_INT &&
                  in->arguments[5].int_value == 64;
    m0_start = mir_value_operand(fn, g, ctx, map, &in->arguments[3]);
    if (cnt.kind != MIR_OPK_VREG) {
      MirVregId lc = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (lc == MIR_VREG_NONE ||
          !mir_emit1(fn, MIR_MOV, mir_op_vreg(lc), cnt, mir_op_none(), 8, 0,
                     0)) {
        return 0;
      }
      cnt = mir_op_vreg(lc);
    }
    MirVregId nc = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (nc == MIR_VREG_NONE ||
        !mir_emit1(fn, MIR_SUB, mir_op_vreg(nc), cnt, m0_start,
                   m0_wide ? 8 : 4, 0, 0)) {
      return 0;
    }
    if (!m0_wide &&
        !mir_emit1(fn, MIR_MOVSX, mir_op_vreg(nc), mir_op_vreg(nc),
                   mir_op_none(), 4, 0, 0)) {
      return 0;
    }
    cnt = mir_op_vreg(nc);
  }
  if (!m0_off_zero || !m0_start_zero) {
    MirOperand eff;
    if (m0_off_zero) {
      eff = m0_start;
    } else if (m0_start_zero) {
      eff = mir_value_operand(fn, g, ctx, map, &in->arguments[4]);
    } else {
      MirOperand off = mir_value_operand(fn, g, ctx, map, &in->arguments[4]);
      MirVregId sum = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (sum == MIR_VREG_NONE ||
          !mir_emit1(fn, MIR_ADD, mir_op_vreg(sum), off, m0_start, 8, 0,
                     0)) {
        return 0;
      }
      eff = mir_op_vreg(sum);
    }
    if (eff.kind == MIR_OPK_IMM) {
      MirVregId ev = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (ev == MIR_VREG_NONE ||
          !mir_emit1(fn, MIR_MOV, mir_op_vreg(ev), eff, mir_op_none(), 8, 0,
                     0)) {
        return 0;
      }
      eff = mir_op_vreg(ev);
    }
    MirVregId scaled = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (scaled == MIR_VREG_NONE) {
      return 0;
    }
    int shift = (size == 8) ? 3 : (size == 4) ? 2 : (size == 2) ? 1 : 0;
    if (shift > 0) {
      if (!mir_emit1(fn, MIR_SHL, mir_op_vreg(scaled), eff,
                     mir_op_imm(shift), 8, 0, 0)) {
        return 0;
      }
    } else if (!mir_emit1(fn, MIR_MOV, mir_op_vreg(scaled), eff,
                          mir_op_none(), 8, 0, 0)) {
      return 0;
    }
    MirVregId adj = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (adj == MIR_VREG_NONE ||
        !mir_emit1(fn, MIR_ADD, mir_op_vreg(adj), base, mir_op_vreg(scaled),
                   8, 0, 0)) {
      return 0;
    }
    base = mir_op_vreg(adj);
  }
  *base_io = base;
  *cnt_io = cnt;
  *m0_start_io = m0_start;
  *m0_start_zero_io = m0_start_zero;
  return 1;
}

static int mir_fill_fold_offset(MirFunction *fn, CodeGenerator *g,
                                BinaryFunctionContext *ctx, MirNameMap *map,
                                const IRInstruction *in, MirOperand *base_io,
                                MirOperand *cnt_io, MirOperand *m2_start_io,
                                int *m2_start_zero_io) {
  MirOperand base = *base_io;
  MirOperand cnt = *cnt_io;
  MirOperand m2_start = *m2_start_io;
  int m2_start_zero = *m2_start_zero_io;
  m2_start_zero = (in->arguments[3].kind == IR_OPERAND_INT &&
                   in->arguments[3].int_value == 0);
  if (cnt.kind != MIR_OPK_VREG) {
    MirVregId lc = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (lc == MIR_VREG_NONE ||
        !mir_emit1(fn, MIR_MOV, mir_op_vreg(lc), cnt, mir_op_none(), 8, 0,
                   0)) {
      return 0;
    }
    cnt = mir_op_vreg(lc);
  }
  if (!m2_start_zero) {
    m2_start = mir_value_operand(fn, g, ctx, map, &in->arguments[3]);
    MirVregId ab = mir_new_vreg(fn, MIR_RC_GP, 8);
    MirVregId lb = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (ab == MIR_VREG_NONE || lb == MIR_VREG_NONE ||
        !mir_emit1(fn, MIR_ADD, mir_op_vreg(ab), base, m2_start, 8, 0, 0) ||
        !mir_emit1(fn, MIR_SUB, mir_op_vreg(lb), cnt, m2_start, 8, 0, 0)) {
      return 0;
    }
    base = mir_op_vreg(ab);
    cnt = mir_op_vreg(lb);
  }
  *base_io = base;
  *cnt_io = cnt;
  *m2_start_io = m2_start;
  *m2_start_zero_io = m2_start_zero;
  return 1;
}

static int mir_lower_fill(MirFunction *fn, CodeGenerator *g,
                        BinaryFunctionContext *ctx, MirNameMap *map,
                        const IRInstruction *in,
                        const MirGlobalWriteback *wb, int *handled) {
  (void)g;
  (void)ctx;
  (void)map;
  (void)wb;
  *handled = 1;
  switch (in->op) {
  case IR_OP_SIMD_FILL: {
    MirOperand base = mir_value_operand(fn, g, ctx, map, &in->lhs);
    MirOperand cnt = mir_value_operand(fn, g, ctx, map, &in->rhs);
    MirOperand val = mir_gp_value_operand(fn, g, ctx, map, &in->arguments[2]);
    long long size = in->arguments[0].int_value;
    long long mode = in->arguments[1].int_value;
    MirOperand m0_start = mir_op_imm(0);
    int m0_start_zero = 1;
    if (mode == 0 &&
        !mir_fill_fold_counted(fn, g, ctx, map, in, &base, &cnt, &m0_start,
                               &m0_start_zero, size)) {
      return 0;
    }
    MirOperand m2_start = mir_op_imm(0);
    int m2_start_zero = 1;
    if (mode == 2 &&
        !mir_fill_fold_offset(fn, g, ctx, map, in, &base, &cnt, &m2_start,
                              &m2_start_zero)) {
      return 0;
    }
    if (!mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RCX, MIR_RC_GP), base,
                   mir_op_none(), 8, 0, 0) ||
        !mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_R8, MIR_RC_GP), cnt,
                   mir_op_none(), 8, 0, 0) ||
        !mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RAX, MIR_RC_GP), val,
                   mir_op_none(), 8, 0, 0)) {
      return 0;
    }
    if (!mir_emit1(fn, MIR_SIMD_FILL, mir_op_imm(size), mir_op_imm(mode),
                   mir_op_none(), (int)size, 0, 0)) {
      return 0;
    }
    if (mode == 0 && in->dest.kind == IR_OPERAND_SYMBOL &&
        !mir_fill_counted_writeback(fn, g, ctx, map, in, cnt, m0_start,
                                    m0_start_zero)) {
      return 0;
    }
    if (mode == 2 && in->dest.kind == IR_OPERAND_SYMBOL &&
        !mir_fill_offset_writeback(fn, g, ctx, map, in, cnt, m2_start,
                                   m2_start_zero, size)) {
      return 0;
    }
    return 1;
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int mir_lower_affine_map(MirFunction *fn, CodeGenerator *g,
                        BinaryFunctionContext *ctx, MirNameMap *map,
                        const IRInstruction *in,
                        const MirGlobalWriteback *wb, int *handled) {
  (void)g;
  (void)ctx;
  (void)map;
  (void)wb;
  *handled = 1;
  if ((in->op == IR_OP_SIMD_AFFINE_MAP_F32 ||
       in->op == IR_OP_SIMD_AFFINE_MAP_F64) &&
      in->argument_count >= 4 &&
      (in->arguments[2].kind != IR_OPERAND_FLOAT ||
       in->arguments[3].kind != IR_OPERAND_FLOAT)) {
    *handled = 0;
    return 0;
  }
  switch (in->op) {
  case IR_OP_SIMD_AFFINE_MAP_F32: {
    MirOperand src = mir_value_operand(fn, g, ctx, map, &in->lhs);
    MirOperand dst = mir_value_operand(fn, g, ctx, map, &in->rhs);
    MirOperand cnt = mir_value_operand(fn, g, ctx, map, &in->arguments[0]);
    if (!mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RCX, MIR_RC_GP), src,
                   mir_op_none(), 8, 0, 0) ||
        !mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RDX, MIR_RC_GP), dst,
                   mir_op_none(), 8, 0, 0) ||
        !mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_R8, MIR_RC_GP), cnt,
                   mir_op_none(), 8, 0, 0)) {
      return 0;
    }
    int a32_runtime = in->arguments[1].kind != IR_OPERAND_FLOAT;
    if (a32_runtime) {
      MirOperand av =
          coerce_float_operand(fn, g, ctx, map, &in->arguments[1], 4);
      if (!mir_emit_fmov(fn, mir_op_phys(BINARY_XMM4, MIR_RC_XMM), av, 4)) {
        return 0;
      }
    }
    long long a_bits =
        a32_runtime ? 0
                    : (long long)(uint32_t)mir_float_bits_at(
                          in->arguments[1].float_value, 4);
    long long b_bits = (long long)(uint32_t)mir_float_bits_at(
        in->arguments[2].float_value, 4);
    long long c_bits = (long long)(uint32_t)mir_float_bits_at(
        in->arguments[3].float_value, 4);
    int b_is_one = in->arguments[2].float_value == 1.0;
    int b_is_zero = in->arguments[2].float_value == 0.0;
    int c_is_zero = in->arguments[3].float_value == 0.0;
    unsigned char flags = (unsigned char)((b_is_one ? 1 : 0) |
                                          (b_is_zero ? 2 : 0) |
                                          (c_is_zero ? 4 : 0) |
                                          (a32_runtime ? 8 : 0));
    return mir_emit1(fn, MIR_SIMD_AFFINE_MAP_F32, mir_op_imm(a_bits),
                     mir_op_imm(b_bits), mir_op_imm(c_bits), 4, 0, flags);
  }

  case IR_OP_SIMD_AFFINE_MAP_F64: {
    MirOperand src = mir_value_operand(fn, g, ctx, map, &in->lhs);
    MirOperand dst = mir_value_operand(fn, g, ctx, map, &in->rhs);
    MirOperand cnt = mir_value_operand(fn, g, ctx, map, &in->arguments[0]);
    if (!mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RCX, MIR_RC_GP), src,
                   mir_op_none(), 8, 0, 0) ||
        !mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RDX, MIR_RC_GP), dst,
                   mir_op_none(), 8, 0, 0) ||
        !mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_R8, MIR_RC_GP), cnt,
                   mir_op_none(), 8, 0, 0)) {
      return 0;
    }
    int a_runtime = in->arguments[1].kind != IR_OPERAND_FLOAT;
    if (a_runtime) {
      MirOperand av = mir_value_operand(fn, g, ctx, map, &in->arguments[1]);
      if (!mir_emit_fmov(fn, mir_op_phys(BINARY_XMM4, MIR_RC_XMM), av, 8)) {
        return 0;
      }
    }
    long long a_bits =
        a_runtime ? 0
                  : (long long)mir_float_bits_at(in->arguments[1].float_value, 8);
    long long b_bits = (long long)mir_float_bits_at(in->arguments[2].float_value, 8);
    long long c_bits = (long long)mir_float_bits_at(in->arguments[3].float_value, 8);
    int b_is_one = in->arguments[2].float_value == 1.0;
    int b_is_zero = in->arguments[2].float_value == 0.0;
    int c_is_zero = in->arguments[3].float_value == 0.0;
    unsigned char flags = (unsigned char)((b_is_one ? 1 : 0) |
                                          (b_is_zero ? 2 : 0) |
                                          (c_is_zero ? 4 : 0) |
                                          (a_runtime ? 8 : 0));
    return mir_emit1(fn, MIR_SIMD_AFFINE_MAP_F64, mir_op_imm(a_bits),
                     mir_op_imm(b_bits), mir_op_imm(c_bits), 8, 0, flags);
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int mir_lower_vloop(MirFunction *fn, CodeGenerator *g,
                        BinaryFunctionContext *ctx, MirNameMap *map,
                        const IRInstruction *in,
                        const MirGlobalWriteback *wb, int *handled) {
  (void)g;
  (void)ctx;
  (void)map;
  (void)wb;
  *handled = 1;
  switch (in->op) {
  case IR_OP_SIMD_VLOOP_I32:
  case IR_OP_SIMD_VLOOP_F64: {
    {
      int bridge = in->argument_count > 5 &&
                   (in->arguments[0].int_value != 0 ||
                    in->arguments[5].int_value != 0);
      if (!bridge) {
        const char *bn[4];
        const IROperand *bs[4];
        int bvn = 0;
        bridge = code_generator_vloop_collect_dist(in, 0, bn, bs, &bvn) >= 0 &&
                 bvn > 3;
      }
      if (bridge) {
        return mir_lower_ir_kernel(fn, g, ctx, map, in);
      }
    }
    static const int kGp[4] = {BINARY_GP_RCX, BINARY_GP_RDX, BINARY_GP_R8,
                               BINARY_GP_R9};
    const char *vnames[4];
    const IROperand *vsrcs[4];
    int vn = 0;
    if (code_generator_vloop_collect_dist(in, 0, vnames, vsrcs, &vn) < 0 ||
        vn > 3) {
      return 0;
    }
    for (int vk = 0; vk < vn; vk++) {
      MirOperand v = mir_value_operand(fn, g, ctx, map, vsrcs[vk]);
      if (!mir_emit1(fn, MIR_MOV, mir_op_phys(kGp[vk], MIR_RC_GP), v,
                     mir_op_none(), 8, 0, 0)) {
        return 0;
      }
    }
    MirOperand cnt = mir_value_operand(fn, g, ctx, map, &in->lhs);
    if (!mir_emit1(fn, MIR_MOV, mir_op_phys(kGp[vn], MIR_RC_GP), cnt,
                   mir_op_none(), 8, 0, 0)) {
      return 0;
    }
    MirInst v;
    memset(&v, 0, sizeof(v));
    v.op = MIR_SIMD_VLOOP;
    v.ir_index = -1;
    v.aux = in;
    return mir_emit(fn, &v);
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int mir_lower_silu(MirFunction *fn, CodeGenerator *g,
                        BinaryFunctionContext *ctx, MirNameMap *map,
                        const IRInstruction *in,
                        const MirGlobalWriteback *wb, int *handled) {
  (void)g;
  (void)ctx;
  (void)map;
  (void)wb;
  *handled = 1;
  switch (in->op) {
  case IR_OP_SIMD_SILU_F32: {
    int has_mul = (in->rhs.kind == IR_OPERAND_TEMP ||
                   in->rhs.kind == IR_OPERAND_SYMBOL);
    MirOperand gbase = mir_value_operand(fn, g, ctx, map, &in->lhs);
    MirOperand cnt = mir_value_operand(fn, g, ctx, map, &in->arguments[0]);
    if (!mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RCX, MIR_RC_GP), gbase,
                   mir_op_none(), 8, 0, 0) ||
        !mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_R8, MIR_RC_GP), cnt,
                   mir_op_none(), 8, 0, 0)) {
      return 0;
    }
    if (has_mul) {
      MirOperand ubase = mir_value_operand(fn, g, ctx, map, &in->rhs);
      if (!mir_emit1(fn, MIR_MOV, mir_op_phys(BINARY_GP_RDX, MIR_RC_GP), ubase,
                     mir_op_none(), 8, 0, 0)) {
        return 0;
      }
    }
    return mir_emit1(fn, MIR_SIMD_SILU_F32, mir_op_imm(has_mul ? 1 : 0),
                     mir_op_none(), mir_op_none(), 4, 0, 0);
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int mir_lower_address_of(MirFunction *fn, CodeGenerator *g,
                        BinaryFunctionContext *ctx, MirNameMap *map,
                        const IRInstruction *in,
                        const MirGlobalWriteback *wb, int *handled) {
  (void)g;
  (void)ctx;
  (void)map;
  (void)wb;
  *handled = 1;
  switch (in->op) {
  case IR_OP_ADDRESS_OF: {
    MirOperand dst = mir_value_operand(fn, g, ctx, map, &in->dest);
    const IRFunction *irf =
        ctx && ctx->function_name
            ? code_generator_find_ir_function_binary(g, ctx->function_name)
            : NULL;
    MirAddrofKind ak = mir_addressof_kind(g, irf, in);
    if (ak == MIR_ADDROF_INDIRECT_PARAM) {
      MirOperand ptr = mir_value_operand(fn, g, ctx, map, &in->lhs);
      return mir_emit1(fn, MIR_MOV, dst, ptr, mir_op_none(), 8, 0, 0);
    }
    if (ak == MIR_ADDROF_GLOBAL) {
      const CgSym *s = g->ir_program
                      ? code_generator_lookup_symbol(g, in->lhs.name)
                      : NULL;
      int is_extern = (s && s->is_extern) ? 1 : 0;
      return mir_emit1(fn, MIR_LEA_GLOBAL, dst, mir_op_symbol(in->lhs.name),
                       mir_op_none(), 8, is_extern, 0);
    }
    if (ak == MIR_ADDROF_FUNCTION) {
      const CgSym *s = g->ir_program
                      ? code_generator_lookup_symbol(g, in->lhs.name)
                      : NULL;
      int is_extern = (s && s->is_extern) ? 1 : 0;
      return mir_emit1(fn, MIR_LEA_FUNC, dst, mir_op_symbol(in->lhs.name),
                       mir_op_none(), 8, is_extern, 0);
    }
    MirOperand src = mir_value_operand(fn, g, ctx, map, &in->lhs);
    if (src.kind != MIR_OPK_VREG) {
      fn->has_error = 1;
      return 0;
    }
    fn->vregs[src.vreg].address_taken = 1;
    {
      int is_param = 0;
      const MtlcType *lt = mir_local_or_param_type(g, irf, in->lhs.name, &is_param);
      if (lt && !is_param && code_generator_type_is_aggregate(lt) &&
          code_generator_abi_classify(lt) == ABI_PASS_INDIRECT) {
        size_t sz = code_generator_abi_type_size(lt);
        fn->vregs[src.vreg].home_bytes = (int)((sz + 7) & ~(size_t)7);
      }
      if (lt && !code_generator_type_is_aggregate(lt) &&
          code_generator_binary_resolved_type_float_bits(lt) == 0) {
        int w = code_generator_binary_resolved_type_scalar_size(lt);
        if (w == 1 || w == 2 || w == 4) {
          fn->vregs[src.vreg].home_width = w;
          fn->vregs[src.vreg].home_signed =
              code_generator_binary_resolved_type_is_signed_integer(lt);
        }
      }
      if (lt && (lt->kind == MTLC_TYPE_FLOAT16 || lt->kind == MTLC_TYPE_BFLOAT16)) {
        fn->vregs[src.vreg].home_width = 2;
        fn->vregs[src.vreg].home_signed = 0;
      }
      if (!is_param &&
          binary_function_local_is_safety_described(irf, in->lhs.name)) {
        fn->vregs[src.vreg].home_granule = 1;
        if (lt) {
          size_t sz = code_generator_abi_type_size(lt);
          int need = (int)((sz + 7) & ~(size_t)7);
          if (need > fn->vregs[src.vreg].home_bytes) {
            fn->vregs[src.vreg].home_bytes = need;
          }
        }
      }
    }
    return mir_emit1(fn, MIR_LEA_LOCAL, dst, src, mir_op_none(), 8, 0, 0);
  }

  default:
    *handled = 0;
    break;
  }
  return 0;
}

static int mir_lower_instruction(MirFunction *fn, CodeGenerator *g,
                                 BinaryFunctionContext *ctx, MirNameMap *map,
                                 const IRInstruction *in,
                                 const MirGlobalWriteback *wb) {
  static int (*const LOWERERS[])(MirFunction *, CodeGenerator *,
                                 BinaryFunctionContext *, MirNameMap *,
                                 const IRInstruction *,
                                 const MirGlobalWriteback *, int *) = {
      mir_lower_control,
      mir_lower_assign,
      mir_lower_binary,
      mir_lower_unary,
      mir_lower_cast,
      mir_lower_load,
      mir_lower_store,
      mir_lower_select,
      mir_lower_alloc,
      mir_lower_return,
      mir_lower_call,
      mir_lower_call_indirect,
      mir_lower_slp_mac,
      mir_lower_fill,
      mir_lower_affine_map,
      mir_lower_vloop,
      mir_lower_silu,
      mir_lower_address_of};
  size_t lowerer;

  for (lowerer = 0; lowerer < sizeof(LOWERERS) / sizeof(LOWERERS[0]);
       lowerer++) {
    int handled = 0;
    int lowered = LOWERERS[lowerer](fn, g, ctx, map, in, wb, &handled);
    if (handled) {
      return lowered;
    }
  }
  if (mir_ir_kernel_index_for_op(in->op) >= 0) {
    return mir_lower_ir_kernel(fn, g, ctx, map, in);
  }
  fn->has_error = 1;
  return 0;
}

typedef struct {
  int valid;
  IROperand base;
  IROperand index;
  int scale;
  long long disp;
} MirAddrFold;

typedef struct {
  const char *name;
  int reads;
  int addr_reads;
  long def_index;
  int def_count;
  int store_dests;
} MirTempUse;

typedef struct MirTempUseIndex {
  MirTempUse *items;
  size_t count;
  size_t capacity;
  size_t *buckets;
  size_t bucket_count;
} MirTempUseIndex;

static void mir_temp_use_destroy(MirTempUseIndex *ix) {
  free(ix->items);
  free(ix->buckets);
  ix->items = NULL;
  ix->buckets = NULL;
  ix->count = ix->capacity = ix->bucket_count = 0;
}

static MirTempUse *mir_temp_use_slot(MirTempUseIndex *ix, const char *name) {
  size_t h = mettle_fnv1a_hash(name);
  size_t b = h & (ix->bucket_count - 1);
  while (ix->buckets[b]) {
    MirTempUse *e = &ix->items[ix->buckets[b] - 1];
    if (strcmp(e->name, name) == 0) {
      return e;
    }
    b = (b + 1) & (ix->bucket_count - 1);
  }
  if (ix->count >= ix->capacity) {
    size_t nc = ix->capacity ? ix->capacity * 2 : 32;
    MirTempUse *grown = (MirTempUse *)realloc(ix->items, nc * sizeof(MirTempUse));
    if (!grown) {
      return NULL;
    }
    ix->items = grown;
    ix->capacity = nc;
  }
  ix->items[ix->count].name = name;
  ix->items[ix->count].reads = 0;
  ix->items[ix->count].addr_reads = 0;
  ix->items[ix->count].def_index = -1;
  ix->items[ix->count].def_count = 0;
  ix->items[ix->count].store_dests = 0;
  ix->count++;
  ix->buckets[b] = ix->count;

  if ((ix->count + 1) * 4 >= ix->bucket_count * 3) {
    size_t nb = ix->bucket_count * 2;
    size_t *fresh = (size_t *)calloc(nb, sizeof(size_t));
    if (!fresh) {
      return NULL;
    }
    for (size_t i = 0; i < ix->count; i++) {
      size_t nbk = mettle_fnv1a_hash(ix->items[i].name) & (nb - 1);
      while (fresh[nbk]) {
        nbk = (nbk + 1) & (nb - 1);
      }
      fresh[nbk] = i + 1;
    }
    free(ix->buckets);
    ix->buckets = fresh;
    ix->bucket_count = nb;
  }
  return &ix->items[ix->count - 1];
}

static int mir_temp_use_build(const IRFunction *f, MirTempUseIndex *ix) {
  memset(ix, 0, sizeof(*ix));
  ix->bucket_count = 64;
  while (ix->bucket_count < (f->instruction_count + 1) * 2) {
    ix->bucket_count *= 2;
  }
  ix->buckets = (size_t *)calloc(ix->bucket_count, sizeof(size_t));
  if (!ix->buckets) {
    return 0;
  }
  for (size_t i = 0; i < f->instruction_count; i++) {
    const IRInstruction *in = &f->instructions[i];
    const IROperand *reads[3];
    int nreads = 0;
    if (ir_operand_is_temp(&in->lhs)) {
      reads[nreads++] = &in->lhs;
    }
    if (ir_operand_is_temp(&in->rhs)) {
      reads[nreads++] = &in->rhs;
    }
    if (in->op == IR_OP_STORE && in->dest.kind == IR_OPERAND_TEMP &&
        in->dest.name) {
      reads[nreads++] = &in->dest;
    }
    const IROperand *addr_read = NULL;
    if (!in->is_float) {
      if (in->op == IR_OP_LOAD && in->lhs.kind == IR_OPERAND_TEMP &&
          in->lhs.name) {
        addr_read = &in->lhs;
      } else if (in->op == IR_OP_STORE && in->dest.kind == IR_OPERAND_TEMP &&
                 in->dest.name) {
        addr_read = &in->dest;
      }
    }
    for (size_t a = 0; a < in->argument_count; a++) {
      const IROperand *arg = &in->arguments[a];
      if (arg->kind != IR_OPERAND_TEMP || !arg->name) {
        continue;
      }
      MirTempUse *e = mir_temp_use_slot(ix, arg->name);
      if (!e) {
        mir_temp_use_destroy(ix);
        return 0;
      }
      e->reads++;
    }
    for (int k = 0; k < nreads; k++) {
      MirTempUse *e = mir_temp_use_slot(ix, reads[k]->name);
      if (!e) {
        mir_temp_use_destroy(ix);
        return 0;
      }
      e->reads++;
      if (reads[k] == addr_read) {
        e->addr_reads++;
      }
    }
    if (ir_operand_is_temp(&in->dest)) {
      MirTempUse *e = mir_temp_use_slot(ix, in->dest.name);
      if (!e) {
        mir_temp_use_destroy(ix);
        return 0;
      }
      if (e->def_index < 0) {
        e->def_index = (long)i;
      }
      if (in->op != IR_OP_STORE) {
        e->def_count++;
      } else {
        e->store_dests++;
      }
    }
  }
  return 1;
}

static const MirTempUse *mir_temp_use_find(const MirTempUseIndex *ix,
                                           const char *name) {
  size_t b = mettle_fnv1a_hash(name) & (ix->bucket_count - 1);
  while (ix->buckets[b]) {
    const MirTempUse *e = &ix->items[ix->buckets[b] - 1];
    if (strcmp(e->name, name) == 0) {
      return e;
    }
    b = (b + 1) & (ix->bucket_count - 1);
  }
  return NULL;
}

static int mir_temp_def_census(const struct MirTempUseIndex *ix,
                               const char *name, int *defs_out,
                               long *first_def_out) {
  const MirTempUse *e = mir_temp_use_find(ix, name);
  if (!e) {
    return 0;
  }
  *defs_out = e->def_count + e->store_dests;
  *first_def_out = e->def_index;
  return 1;
}

static int mir_temp_read_count(const MirTempUseIndex *ix, const char *name) {
  const MirTempUse *e = mir_temp_use_find(ix, name);
  return e ? e->reads : 0;
}

static long mir_temp_def_index(const MirTempUseIndex *ix, const char *name) {
  const MirTempUse *e = mir_temp_use_find(ix, name);
  return e && e->def_count == 1 ? e->def_index : -1;
}

static int mir_temp_reads_are_all_addresses(const MirTempUseIndex *ix,
                                            const char *name, int *reads_out) {
  const MirTempUse *e = mir_temp_use_find(ix, name);
  if (!e || e->reads < 1) {
    return 0;
  }
  if (reads_out) {
    *reads_out = e->reads;
  }
  if (e->reads == 1) {
    return 1;
  }
  return e->def_count == 1 && e->reads == e->addr_reads;
}

static int mir_instruction_defines_operand(const IRInstruction *in,
                                           const IROperand *operand) {
  if (in->op == IR_OP_NOP || in->op == IR_OP_STORE) {
    return 0;
  }
  if (!operand || !operand->name || in->dest.kind != operand->kind ||
      !in->dest.name) {
    return 0;
  }
  if (operand->kind != IR_OPERAND_SYMBOL && operand->kind != IR_OPERAND_TEMP) {
    return 0;
  }
  return strcmp(in->dest.name, operand->name) == 0;
}

#define MIR_ADDR_FOLD_SCAN_LIMIT 256

static int mir_addr_fold_multiuse_safe(const IRFunction *f, size_t def_index,
                                       const char *addr_name,
                                       const IROperand *base,
                                       const IROperand *index, int expected) {
  int seen = 0;
  int base_is_symbol = (base->kind == IR_OPERAND_SYMBOL);
  int index_is_symbol = (index->kind == IR_OPERAND_SYMBOL);
  size_t limit = def_index + 1 + MIR_ADDR_FOLD_SCAN_LIMIT;
  if (limit > f->instruction_count) {
    limit = f->instruction_count;
  }
  for (size_t k = def_index + 1; k < limit; k++) {
    const IRInstruction *in = &f->instructions[k];
    const IROperand *addr = NULL;
    if (in->op == IR_OP_LOAD) {
      addr = &in->lhs;
    } else if (in->op == IR_OP_STORE) {
      addr = &in->dest;
    }
    if (addr && addr->kind == IR_OPERAND_TEMP && addr->name &&
        strcmp(addr->name, addr_name) == 0) {
      seen++;
      if (seen == expected) {
        return 1;
      }
      continue;
    }
    if ((in->op == IR_OP_CALL || in->op == IR_OP_CALL_INDIRECT) &&
        (base_is_symbol || index_is_symbol)) {
      return 0;
    }
    if (mir_instruction_defines_operand(in, base) ||
        mir_instruction_defines_operand(in, index)) {
      return 0;
    }
  }
  return 0;
}

static long mir_fold_index_constant_offset(const IRFunction *f,
                                           const MirTempUseIndex *uses,
                                           IROperand *index, int scale,
                                           long long *disp) {
  if (index->kind != IR_OPERAND_TEMP || !index->name) {
    return -1;
  }
  if (mir_temp_read_count(uses, index->name) != 1) {
    return -1;
  }
  long pi = mir_temp_def_index(uses, index->name);
  if (pi < 0) {
    return -1;
  }
  const IRInstruction *p = &f->instructions[pi];
  if (p->op != IR_OP_BINARY || p->is_float || !p->text) {
    return -1;
  }
  int subtract = strcmp(p->text, "-") == 0;
  if (!subtract && strcmp(p->text, "+") != 0) {
    return -1;
  }
  const IROperand *var = NULL;
  long long konst = 0;
  if (p->rhs.kind == IR_OPERAND_INT &&
      (p->lhs.kind == IR_OPERAND_TEMP || p->lhs.kind == IR_OPERAND_SYMBOL)) {
    var = &p->lhs;
    konst = subtract ? -p->rhs.int_value : p->rhs.int_value;
  } else if (!subtract && p->lhs.kind == IR_OPERAND_INT &&
             (p->rhs.kind == IR_OPERAND_TEMP ||
              p->rhs.kind == IR_OPERAND_SYMBOL)) {
    var = &p->rhs;
    konst = p->lhs.int_value;
  } else {
    return -1;
  }
  if (!var->name) {
    return -1;
  }
  long long offset = konst * (long long)scale;
  long long total = *disp + offset;
  if (offset / (scale ? scale : 1) != konst || total < -2147483648LL ||
      total > 2147483647LL) {
    return -1;
  }
  *index = *var;
  *disp = total;
  return pi;
}

static int mir_decode_scale(const IRInstruction *p, IROperand *index,
                            int *scale) {
  if (p->op != IR_OP_BINARY || p->is_float || !p->text) {
    return 0;
  }
  if (strcmp(p->text, "<<") == 0 && p->rhs.kind == IR_OPERAND_INT) {
    long long k = p->rhs.int_value;
    if (k < 0 || k > 3) {
      return 0;
    }
    *index = p->lhs;
    *scale = 1 << k;
    return 1;
  }
  if (strcmp(p->text, "*") == 0) {
    const IROperand *konst = NULL, *var = NULL;
    if (p->rhs.kind == IR_OPERAND_INT) {
      konst = &p->rhs;
      var = &p->lhs;
    } else if (p->lhs.kind == IR_OPERAND_INT) {
      konst = &p->lhs;
      var = &p->rhs;
    } else {
      return 0;
    }
    long long c = konst->int_value;
    if (c == 1 || c == 2 || c == 4 || c == 8) {
      *index = *var;
      *scale = (int)c;
      return 1;
    }
  }
  return 0;
}

static void mir_compute_const_compare_skips(CodeGenerator *g,
                                            BinaryFunctionContext *ctx,
                                            IRFunction *f,
                                            const MirTempUseIndex *uses,
                                            char *skip) {
  for (size_t i = 0; i + 1 < f->instruction_count; i++) {
    if (!mir_fuses_compare_branch(g, f, i, uses)) {
      continue;
    }
    const IRInstruction *cmp = &f->instructions[i];
    if (cmp->is_float || cmp->rhs.kind != IR_OPERAND_TEMP || !cmp->rhs.name) {
      continue;
    }
    long long imm;
    if (!mir_fused_cmp_imm(g, ctx, f, &cmp->rhs, &imm, uses)) {
      continue;
    }
    if (mir_temp_read_count(uses, cmp->rhs.name) != 1) {
      continue;
    }
    long def = mir_temp_def_index(uses, cmp->rhs.name);
    if (def >= 0) {
      skip[def] = 1;
    }
  }
}

static long mir_temp_single_def(const IRFunction *f, const char *name) {
  long found = -1;
  size_t i;
  for (i = 0; i < f->instruction_count; i++) {
    const IRInstruction *in = &f->instructions[i];
    if (in->op == IR_OP_NOP || in->op == IR_OP_STORE) {
      continue;
    }
    if (ir_operand_is_temp(&in->dest) &&
        strcmp(in->dest.name, name) == 0) {
      if (found >= 0) {
        return -1;
      }
      found = (long)i;
    }
  }
  return found;
}

static long mir_select_condition_compare(const IRFunction *f,
                                         const MirTempUseIndex *uses,
                                         const IRInstruction *sel) {
  long def;
  const IRInstruction *cmp;
  if (sel->op != IR_OP_SELECT || sel->lhs.kind != IR_OPERAND_TEMP ||
      !sel->lhs.name || sel->is_float) {
    return -1;
  }
  if (uses) {
    const MirTempUse *e = mir_temp_use_find(uses, sel->lhs.name);
    if (!e || e->reads != 1 || e->def_count != 1 || e->def_index < 0 ||
        f->instructions[e->def_index].op == IR_OP_STORE) {
      return -1;
    }
    def = e->def_index;
  } else {
    if (mir_temp_use_count(f, sel->lhs.name) != 1) {
      return -1;
    }
    def = mir_temp_single_def(f, sel->lhs.name);
  }
  if (def < 0) {
    return -1;
  }
  cmp = &f->instructions[def];
  if (cmp->op != IR_OP_BINARY || cmp->is_float || !cmp->text ||
      !mir_is_comparison(cmp->text)) {
    return -1;
  }
  return def;
}

static void mir_compute_select_compare_skips(const IRFunction *f,
                                             const MirTempUseIndex *uses,
                                             char *skip) {
  size_t i;
  for (i = 0; i < f->instruction_count; i++) {
    long def = mir_select_condition_compare(f, uses, &f->instructions[i]);
    if (def >= 0) {
      skip[def] = 1;
    }
  }
}

static int mir_addr_base_operand_kind(const IROperand *operand) {
  return operand && operand->name &&
         (operand->kind == IR_OPERAND_TEMP ||
          operand->kind == IR_OPERAND_SYMBOL);
}

static int mir_addr_fold_through_inner_add(const IRFunction *f,
                                           const MirTempUseIndex *uses,
                                           const IROperand *outer_base,
                                           const char *access_addr_name,
                                           IROperand *base, IROperand *index,
                                           int *scale, long *inner,
                                           long *index_def) {
  if (!outer_base || outer_base->kind != IR_OPERAND_TEMP || !outer_base->name) {
    return 0;
  }
  if (mir_temp_read_count(uses, outer_base->name) != 1) {
    return 0;
  }
  long ii = mir_temp_def_index(uses, outer_base->name);
  if (ii < 0) {
    return 0;
  }
  const IRInstruction *inner_add = &f->instructions[ii];
  if (inner_add->op != IR_OP_BINARY || inner_add->is_float || !inner_add->text ||
      strcmp(inner_add->text, "+") != 0) {
    return 0;
  }
  const IROperand *order[2][2] = {{&inner_add->lhs, &inner_add->rhs},
                                  {&inner_add->rhs, &inner_add->lhs}};
  for (int t = 0; t < 2; t++) {
    const IROperand *b = order[t][0];
    const IROperand *x = order[t][1];
    if (!mir_addr_base_operand_kind(b) || !mir_addr_base_operand_kind(x)) {
      continue;
    }
    IROperand idx = *x;
    int sc = 1;
    long xdef = -1;
    if (x->kind == IR_OPERAND_TEMP && x->name &&
        mir_temp_read_count(uses, x->name) == 1) {
      long xi = mir_temp_def_index(uses, x->name);
      IROperand decoded;
      int decoded_scale;
      if (xi >= 0 && mir_decode_scale(&f->instructions[xi], &decoded,
                                      &decoded_scale) &&
          mir_addr_base_operand_kind(&decoded)) {
        idx = decoded;
        sc = decoded_scale;
        xdef = xi;
      }
    }
    if (!mir_addr_fold_multiuse_safe(f, (size_t)ii, access_addr_name, b, &idx,
                                     1)) {
      continue;
    }
    *base = *b;
    *index = idx;
    *scale = sc;
    *inner = ii;
    *index_def = xdef;
    return 1;
  }
  return 0;
}

static void mir_compute_address_fold_at(const IRFunction *f, MirAddrFold *folds, char *skip, const MirTempUseIndex *uses) {
for (size_t i = 0; i < f->instruction_count; i++) {
  const IRInstruction *in = &f->instructions[i];
  const IROperand *addr;
  if (in->op == IR_OP_LOAD) {
    addr = &in->lhs;
  } else if (in->op == IR_OP_STORE) {
    addr = &in->dest;
  } else {
    continue;
  }
  if (in->is_float || addr->kind != IR_OPERAND_TEMP || !addr->name) {
    continue;
  }
  int addr_reads = 0;
  if (!mir_temp_reads_are_all_addresses(uses, addr->name, &addr_reads)) {
    continue;
  }
  long ai = mir_temp_def_index(uses, addr->name);
  if (ai < 0) {
    continue;
  }
  const IRInstruction *padd = &f->instructions[ai];
  if (padd->op != IR_OP_BINARY || padd->is_float || !padd->text ||
      strcmp(padd->text, "+") != 0) {
    continue;
  }
  const IROperand *order[2][2] = {{&padd->lhs, &padd->rhs},
                                  {&padd->rhs, &padd->lhs}};
  for (int t = 0; t < 2; t++) {
    const IROperand *base = order[t][0];
    const IROperand *scaled = order[t][1];
    if (scaled->kind != IR_OPERAND_TEMP || !scaled->name ||
        (base->kind != IR_OPERAND_TEMP && base->kind != IR_OPERAND_SYMBOL)) {
      continue;
    }
    int scaled_reads = mir_temp_read_count(uses, scaled->name);
    if (scaled_reads < 1) {
      continue;
    }
    long si = mir_temp_def_index(uses, scaled->name);
    if (si < 0) {
      continue;
    }
    IROperand index;
    int scale;
    if (!mir_decode_scale(&f->instructions[si], &index, &scale)) {
      continue;
    }
    long long disp = 0;
    long offset_producer =
        mir_fold_index_constant_offset(f, uses, &index, scale, &disp);
    if (addr_reads > 1 &&
        !mir_addr_fold_multiuse_safe(f, (size_t)ai, addr->name, base, &index,
                                     addr_reads)) {
      continue;
    }
    folds[i].valid = 1;
    folds[i].base = *base;
    folds[i].index = index;
    folds[i].scale = scale;
    folds[i].disp = disp;
    skip[ai] = 1;
    if (scaled_reads == 1) {
      skip[si] = 1;
      if (offset_producer >= 0) {
        skip[offset_producer] = 1;
      }
    }
    break;
  }

  if (!folds[i].valid) {
    const IROperand *o0 = &padd->lhs;
    const IROperand *o1 = &padd->rhs;
    int o0_reg = (o0->kind == IR_OPERAND_TEMP || o0->kind == IR_OPERAND_SYMBOL);
    int o1_reg = (o1->kind == IR_OPERAND_TEMP || o1->kind == IR_OPERAND_SYMBOL);
    if (o0_reg && o1_reg &&
        (addr_reads == 1 ||
         mir_addr_fold_multiuse_safe(f, (size_t)ai, addr->name, o0, o1,
                                     addr_reads))) {
      IROperand index = *o1;
      IROperand base = *o0;
      long long disp = 0;
      long offset_producer =
          mir_fold_index_constant_offset(f, uses, &index, 1, &disp);
      if (offset_producer < 0) {
        index = *o0;
        base = *o1;
        offset_producer =
            mir_fold_index_constant_offset(f, uses, &index, 1, &disp);
        if (offset_producer < 0) {
          index = *o1;
          base = *o0;
        }
      }
      folds[i].valid = 1;
      folds[i].base = base;
      folds[i].index = index;
      folds[i].scale = 1;
      folds[i].disp = disp;
      skip[ai] = 1;
      if (offset_producer >= 0) {
        skip[offset_producer] = 1;
      }
    }
  }

  if (!folds[i].valid) {
    const IROperand *o0 = &padd->lhs;
    const IROperand *o1 = &padd->rhs;
    const IROperand *base = NULL;
    const IROperand *cst = NULL;
    int base_is_symbol = 0;
    if (mir_addr_base_operand_kind(o0) && o1->kind == IR_OPERAND_INT) {
      base = o0;
      cst = o1;
    } else if (mir_addr_base_operand_kind(o1) &&
               o0->kind == IR_OPERAND_INT) {
      base = o1;
      cst = o0;
    }
    base_is_symbol = base && base->kind == IR_OPERAND_SYMBOL;
    if (base && cst->int_value >= -2147483648LL &&
        cst->int_value <= 2147483647LL &&
        ((addr_reads == 1 && !base_is_symbol) ||
         mir_addr_fold_multiuse_safe(f, (size_t)ai, addr->name, base, cst,
                                     addr_reads))) {
      IROperand deep_base;
      IROperand deep_index;
      int deep_scale = 1;
      long inner = -1;
      long index_def = -1;
      if (addr_reads == 1 &&
          mir_addr_fold_through_inner_add(f, uses, base, addr->name,
                                          &deep_base, &deep_index,
                                          &deep_scale, &inner, &index_def)) {
        folds[i].valid = 1;
        folds[i].base = deep_base;
        folds[i].index = deep_index;
        folds[i].scale = deep_scale;
        folds[i].disp = cst->int_value;
        skip[ai] = 1;
        skip[inner] = 1;
        if (index_def >= 0) {
          skip[index_def] = 1;
        }
      } else {
        folds[i].valid = 1;
        folds[i].base = *base;
        folds[i].index = *cst;
        folds[i].scale = 1;
        skip[ai] = 1;
      }
    }
  }
}
}

static void mir_compute_address_folds(const IRFunction *f,
                                      const MirTempUseIndex *uses, char *skip,
                                      MirAddrFold *folds) {
  mir_compute_address_fold_at(f, folds, skip, uses);
}

static int mir_emit_folded_store(MirFunction *fn, MirOperand mem, MirOperand val,
                                 int size) {
  if (size == 1 || size == 2 || size == 4 || size == 8) {
    return mir_emit1(fn, MIR_MOV, mem, val, mir_op_none(), size, 0, 0);
  }
  MirVregId dst_base = mir_new_vreg(fn, MIR_RC_GP, 8);
  if (dst_base == MIR_VREG_NONE || val.kind != MIR_OPK_VREG ||
      !mir_emit1(fn, MIR_LEA, mir_op_vreg(dst_base), mem, mir_op_none(), 8, 0, 0)) {
    fn->has_error = 1;
    return 0;
  }
  return mir_emit_struct_copy(fn, dst_base, val.vreg, size);
}

static int mir_lower_folded_access(MirFunction *fn, CodeGenerator *g,
                                   BinaryFunctionContext *ctx, MirNameMap *map,
                                   const IRInstruction *in,
                                   const MirAddrFold *fold) {
  MirOperand baseo = mir_value_operand(fn, g, ctx, map, &fold->base);
  if (baseo.kind != MIR_OPK_VREG) {
    fn->has_error = 1;
    return 0;
  }
  MirOperand mem;
  if (fold->index.kind == IR_OPERAND_INT) {
    long long disp = fold->index.int_value * (long long)fold->scale + fold->disp;
    if (disp < -2147483648LL || disp > 2147483647LL) {
      MirVregId far = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (far == MIR_VREG_NONE ||
          !mir_emit1(fn, MIR_MOV, mir_op_vreg(far), mir_op_imm(disp),
                     mir_op_none(), 8, 0, 0)) {
        fn->has_error = 1;
        return 0;
      }
      mem = mir_op_mem_vreg(baseo.vreg, far, 1, 0);
    } else {
      mem = mir_op_mem_vreg(baseo.vreg, MIR_VREG_NONE, 0, (int)disp);
    }
  } else {
    MirOperand idxo = mir_value_operand(fn, g, ctx, map, &fold->index);
    if (idxo.kind != MIR_OPK_VREG) {
      fn->has_error = 1;
      return 0;
    }
    if (fold->disp < -2147483648LL || fold->disp > 2147483647LL) {
      MirVregId far = mir_new_vreg(fn, MIR_RC_GP, 8);
      MirVregId moved = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (far == MIR_VREG_NONE || moved == MIR_VREG_NONE ||
          !mir_emit1(fn, MIR_MOV, mir_op_vreg(far), mir_op_imm(fold->disp),
                     mir_op_none(), 8, 0, 0) ||
          !mir_emit1(fn, MIR_ADD, mir_op_vreg(moved), baseo, mir_op_vreg(far),
                     8, 0, 0)) {
        fn->has_error = 1;
        return 0;
      }
      mem = mir_op_mem_vreg(moved, idxo.vreg, fold->scale, 0);
    } else {
      mem = mir_op_mem_vreg(baseo.vreg, idxo.vreg, fold->scale, (int)fold->disp);
    }
  }
  int size = code_generator_binary_get_access_size(g, ctx, &in->rhs);
  if (size <= 0) {
    fn->has_error = 1;
    return 0;
  }
  const IRFunction *sirf =
      ctx && ctx->function_name
          ? code_generator_find_ir_function_binary(g, ctx->function_name)
          : NULL;
  if (in->op == IR_OP_LOAD) {
    if (size == 8 && ir_operand_is_symbol(&in->dest) &&
        mir_name_is_string_local(g, sirf, in->dest.name)) {
      MirVregId ptr = mir_new_vreg(fn, MIR_RC_GP, 8);
      MirOperand dsym = mir_value_operand(fn, g, ctx, map, &in->dest);
      if (ptr == MIR_VREG_NONE || dsym.kind != MIR_OPK_VREG) {
        fn->has_error = 1;
        return 0;
      }
      fn->vregs[dsym.vreg].address_taken = 1;
      if (fn->vregs[dsym.vreg].home_bytes < 16) {
        fn->vregs[dsym.vreg].home_bytes = 16;
      }
      MirVregId db = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (db == MIR_VREG_NONE ||
          !mir_emit1(fn, MIR_MOV, mir_op_vreg(ptr), mem, mir_op_none(), 8, 1,
                     0) ||
          !mir_emit1(fn, MIR_LEA_LOCAL, mir_op_vreg(db), dsym, mir_op_none(), 8,
                     0, 0) ||
          !mir_emit_struct_copy(fn, db, ptr, 16)) {
        return 0;
      }
      return 1;
    }
    MirOperand dst = mir_value_operand(fn, g, ctx, map, &in->dest);
    int sign_ext = !in->is_unsigned &&
                   code_generator_binary_load_needs_sign_extend(g, ctx,
                                                               &in->dest, size);
    return mir_emit1(fn, MIR_MOV, dst, mem, mir_op_none(), size,
                     sign_ext ? 0 : 1, 0);
  }
  if (size == 8 &&
      (in->lhs.kind == IR_OPERAND_SYMBOL || in->lhs.kind == IR_OPERAND_TEMP) &&
      in->lhs.name) {
    int hsz = (in->lhs.kind == IR_OPERAND_SYMBOL)
                  ? (mir_name_is_string_local(g, sirf, in->lhs.name) ? 16 : 0)
                  : mir_struct_temp_size(g, sirf, in->lhs.name);
    if (hsz > 0) {
      MirVregId sb =
          mir_emit_indirect_source_addr(fn, g, ctx, map, sirf, &in->lhs, hsz);
      if (sb == MIR_VREG_NONE) {
        return 0;
      }
      return mir_emit1(fn, MIR_MOV, mem, mir_op_vreg(sb), mir_op_none(), 8, 0,
                       0);
    }
  }
  return mir_emit_folded_store(fn, mem, mir_value_operand(fn, g, ctx, map, &in->lhs), size);
}

static int mir_op_low32_is_self_contained(MirOpcode op) {
  switch (op) {
  case MIR_ADD:
  case MIR_SUB:
  case MIR_AND:
  case MIR_OR:
  case MIR_XOR:
  case MIR_NEG:
  case MIR_NOT:
  case MIR_IMUL:
    return 1;
  default:
    return 0;
  }
}

static void mir_canonicalize_commutative(MirFunction *fn) {
  if (!fn) {
    return;
  }
  for (size_t i = 0; i < fn->insn_count; i++) {
    MirInst *in = &fn->insns[i];
    int commutative = in->op == MIR_ADD || in->op == MIR_IMUL ||
                      in->op == MIR_AND || in->op == MIR_OR ||
                      in->op == MIR_XOR;
    if (!commutative || in->is_float) {
      continue;
    }
    if (in->a.kind == MIR_OPK_IMM && in->b.kind != MIR_OPK_IMM) {
      MirOperand swap = in->a;
      in->a = in->b;
      in->b = swap;
    }
  }
}

static void mir_narrow_zero_extended_ops(MirFunction *fn) {
  if (!fn) {
    return;
  }
  for (size_t i = 1; i < fn->insn_count; i++) {
    MirInst *ext = &fn->insns[i];
    if (ext->op != MIR_MOVZX || ext->is_float || ext->width != 4 ||
        ext->dst.kind != MIR_OPK_VREG || ext->a.kind != MIR_OPK_VREG ||
        ext->dst.vreg != ext->a.vreg) {
      continue;
    }
    size_t d = i;
    while (d > 0 && fn->insns[d - 1].op == MIR_NOP) {
      d--;
    }
    if (d == 0) {
      continue;
    }
    MirInst *def = &fn->insns[d - 1];
    if (def->is_float || def->width != 8 || def->dst.kind != MIR_OPK_VREG ||
        def->dst.vreg != ext->dst.vreg ||
        !mir_op_low32_is_self_contained(def->op)) {
      continue;
    }
    def->width = 4;
    ext->op = MIR_NOP;
  }
}

static int mir_op_demand_passes_through(MirOpcode op) {
  switch (op) {
  case MIR_ADD:
  case MIR_SUB:
  case MIR_AND:
  case MIR_OR:
  case MIR_XOR:
  case MIR_NEG:
  case MIR_NOT:
  case MIR_IMUL:
  case MIR_SHL:
  case MIR_MOV:
    return 1;
  default:
    return 0;
  }
}

static int mir_demand_dst_is_low32(const MirInst *in, const char *low32,
                                   size_t n) {
  return in->dst.kind == MIR_OPK_VREG && in->dst.vreg != MIR_VREG_NONE &&
         (size_t)in->dst.vreg < n && low32[in->dst.vreg];
}

typedef struct {
  char *low32;
  size_t n;
  MirVregId *stack;
  size_t sp;
} MirDemandState;

static void mir_demand_veto_vreg(MirDemandState *st, MirVregId v) {
  if (v != MIR_VREG_NONE && (size_t)v < st->n && st->low32[v]) {
    st->low32[v] = 0;
    st->stack[st->sp++] = v;
  }
}

static void mir_demand_veto_push(MirDemandState *st, const MirOperand *op) {
  if (op->kind == MIR_OPK_VREG) {
    mir_demand_veto_vreg(st, op->vreg);
  } else if (op->kind == MIR_OPK_MEM) {
    mir_demand_veto_vreg(st, op->mem.base);
    mir_demand_veto_vreg(st, op->mem.index);
  }
}

static void mir_demand_visit(MirDemandState *st, const MirInst *in) {
  int reads_low32_only = 0;
  if (in->op == MIR_NOP || in->op == MIR_LABEL) {
    return;
  }
  if ((in->op == MIR_MOVZX || in->op == MIR_MOVSX) && in->width <= 4) {
    reads_low32_only = 1;
  } else if ((in->op == MIR_CMP || in->op == MIR_CMPBR ||
              in->op == MIR_TEST) &&
             in->width == 4) {
    reads_low32_only = 1;
  } else if (mir_op_demand_passes_through(in->op)) {
    reads_low32_only = mir_demand_dst_is_low32(in, st->low32, st->n) ||
                       (in->op == MIR_MOV && in->dst.kind == MIR_OPK_MEM &&
                        in->width <= 4);
  }
  if (reads_low32_only) {
    if (in->a.kind == MIR_OPK_MEM) {
      mir_demand_veto_push(st, &in->a);
    }
    if (in->b.kind == MIR_OPK_MEM) {
      mir_demand_veto_push(st, &in->b);
    }
    if (in->dst.kind == MIR_OPK_MEM) {
      mir_demand_veto_push(st, &in->dst);
    }
    return;
  }
  mir_demand_veto_push(st, &in->a);
  mir_demand_veto_push(st, &in->b);
  if (in->dst.kind == MIR_OPK_MEM) {
    mir_demand_veto_push(st, &in->dst);
  }
}

static void mir_drop_dead_extensions(MirFunction *fn) {
  if (!fn || fn->vreg_count == 0) {
    return;
  }
  size_t n = fn->vreg_count;
  char *low32 = (char *)malloc(n);
  MirVregId *stack = (MirVregId *)malloc(n * sizeof(MirVregId));
  size_t *first = (size_t *)calloc(n + 1, sizeof(size_t));
  size_t *defs = (size_t *)malloc((fn->insn_count + 1) * sizeof(size_t));
  if (!low32 || !stack || !first || !defs) {
    free(low32);
    free(stack);
    free(first);
    free(defs);
    return;
  }
  for (size_t v = 0; v < n; v++) {
    low32[v] = (fn->vregs[v].rclass == MIR_RC_GP && !fn->vregs[v].address_taken)
                   ? 1
                   : 0;
  }
  for (size_t i = 0; i < fn->insn_count; i++) {
    const MirInst *in = &fn->insns[i];
    if (mir_op_demand_passes_through(in->op) && in->dst.kind == MIR_OPK_VREG &&
        in->dst.vreg != MIR_VREG_NONE && (size_t)in->dst.vreg < n) {
      first[in->dst.vreg + 1]++;
    }
  }
  for (size_t v = 0; v < n; v++) {
    first[v + 1] += first[v];
  }
  {
    size_t *fill = (size_t *)malloc((n + 1) * sizeof(size_t));
    if (!fill) {
      free(low32);
      free(stack);
      free(first);
      free(defs);
      return;
    }
    memcpy(fill, first, (n + 1) * sizeof(size_t));
    for (size_t i = 0; i < fn->insn_count; i++) {
      const MirInst *in = &fn->insns[i];
      if (mir_op_demand_passes_through(in->op) &&
          in->dst.kind == MIR_OPK_VREG && in->dst.vreg != MIR_VREG_NONE &&
          (size_t)in->dst.vreg < n) {
        defs[fill[in->dst.vreg]++] = i;
      }
    }
    free(fill);
  }

  MirDemandState st = {low32, n, stack, 0};
  for (size_t i = 0; i < fn->insn_count; i++) {
    mir_demand_visit(&st, &fn->insns[i]);
  }
  while (st.sp > 0) {
    MirVregId v = st.stack[--st.sp];
    for (size_t k = first[v]; k < first[v + 1]; k++) {
      mir_demand_visit(&st, &fn->insns[defs[k]]);
    }
  }
  free(stack);
  free(first);
  free(defs);

  for (size_t i = 0; i < fn->insn_count; i++) {
    MirInst *in = &fn->insns[i];
    if ((in->op != MIR_MOVSX && in->op != MIR_MOVZX) || in->is_float ||
        in->width != 4 || in->a.kind != MIR_OPK_VREG ||
        in->dst.kind != MIR_OPK_VREG || !low32[in->dst.vreg]) {
      continue;
    }
    in->op = MIR_MOV;
    in->width = 8;
    in->is_unsigned = 0;
  }

  free(low32);
}

static size_t mir_label_index(const MirFunction *fn, const char *name);

static int mir_vreg_defs_are_sext32(const MirFunction *fn, MirVregId v,
                                    const unsigned char *guarded_add) {
  int defs = 0;
  for (size_t i = 0; i < fn->insn_count; i++) {
    const MirInst *in = &fn->insns[i];
    if (in->op == MIR_NOP || in->dst.kind != MIR_OPK_VREG ||
        in->dst.vreg != v) {
      continue;
    }
    if (in->op == MIR_CMPBR || in->op == MIR_JCC || in->op == MIR_JMP) {
      continue;
    }
    defs++;
    if (in->op == MIR_MOVSX && in->width == 4) {
      continue;
    }
    if (in->op == MIR_MOV && in->width == 4 && !in->is_unsigned &&
        !in->is_float && in->a.kind == MIR_OPK_MEM) {
      continue;
    }
    if (in->op == MIR_MOV && !in->is_float && in->a.kind == MIR_OPK_IMM &&
        in->a.imm >= -2147483648LL && in->a.imm <= 2147483647LL) {
      continue;
    }
    if (in->op == MIR_ADD && in->width == 8 && !in->is_float &&
        in->a.kind == MIR_OPK_VREG && in->a.vreg == v &&
        in->b.kind == MIR_OPK_IMM && in->b.imm == 1) {
      if (guarded_add && guarded_add[i]) {
        continue;
      }
      size_t nx = i + 1;
      while (nx < fn->insn_count && fn->insns[nx].op == MIR_NOP) {
        nx++;
      }
      if (nx < fn->insn_count && fn->insns[nx].op == MIR_MOVSX &&
          fn->insns[nx].width == 4 &&
          fn->insns[nx].dst.kind == MIR_OPK_VREG &&
          fn->insns[nx].dst.vreg == v &&
          fn->insns[nx].a.kind == MIR_OPK_VREG &&
          fn->insns[nx].a.vreg == v) {
        continue;
      }
    }
    return 0;
  }
  return defs > 0;
}

static int mir_operand_reads_vreg(const MirOperand *op, MirVregId v) {
  if (op->kind == MIR_OPK_VREG && op->vreg == v) {
    return 1;
  }
  if (op->kind == MIR_OPK_MEM &&
      (op->mem.base == v || op->mem.index == v)) {
    return 1;
  }
  return 0;
}

static int mir_sext_label_covered(const MirFunction *fn, size_t l, size_t g,
                                  const unsigned char *visited,
                                  unsigned char *memo);

static int mir_sext_site_covered(const MirFunction *fn, size_t at, size_t g,
                                 const unsigned char *visited,
                                 unsigned char *memo) {
  size_t i = at;
  while (i > 0) {
    if (i == g) {
      return 1;
    }
    if (fn->insns[i].op == MIR_LABEL) {
      return mir_sext_label_covered(fn, i, g, visited, memo);
    }
    i--;
  }
  return 0;
}

static int mir_sext_label_covered(const MirFunction *fn, size_t l, size_t g,
                                  const unsigned char *visited,
                                  unsigned char *memo) {
  if (memo[l] == 1 || memo[l] == 3) {
    return 1;
  }
  if (memo[l] == 2) {
    return 0;
  }
  memo[l] = 3;
  const char *name = fn->insns[l].dst.sym;
  if (!name) {
    memo[l] = 2;
    return 0;
  }
  if (l > 0) {
    size_t p = l - 1;
    while (p > 0 && fn->insns[p].op == MIR_NOP) {
      p--;
    }
    const MirInst *prev = &fn->insns[p];
    if (prev->op != MIR_JMP && prev->op != MIR_RET) {
      if (!visited[p] || !mir_sext_site_covered(fn, p, g, visited, memo)) {
        memo[l] = 2;
        return 0;
      }
    }
  }
  for (size_t j = 0; j < fn->insn_count; j++) {
    const MirInst *jj = &fn->insns[j];
    if (jj->op != MIR_JMP && jj->op != MIR_JCC && jj->op != MIR_CMPBR &&
        jj->op != MIR_BT && jj->op != MIR_FCMPBR) {
      continue;
    }
    if (jj->dst.kind != MIR_OPK_LABEL || !jj->dst.sym ||
        strcmp(jj->dst.sym, name) != 0) {
      continue;
    }
    if (j == g) {
      continue;
    }
    if (!visited[j] || !mir_sext_site_covered(fn, j, g, visited, memo)) {
      memo[l] = 2;
      return 0;
    }
  }
  memo[l] = 1;
  return 1;
}

static int mir_call_returns_canonical_narrow(const MirFunction *fn,
                                             const MirInst *call,
                                             int *is_signed_out) {
  const IRFunction *callee;
  const MtlcType *rt;
  if (!fn->generator || call->op != MIR_CALL ||
      call->dst.kind != MIR_OPK_SYMBOL || !call->dst.sym) {
    return 0;
  }
  callee = code_generator_find_ir_function_binary(fn->generator, call->dst.sym);
  if (!callee || callee->instruction_count == 0 || !callee->return_type_name) {
    return 0;
  }
  rt = code_generator_binary_get_resolved_type(fn->generator,
                                               callee->return_type_name, 1);
  if (!rt || code_generator_type_is_aggregate(rt) ||
      code_generator_binary_resolved_type_float_bits(rt) != 0 ||
      code_generator_binary_resolved_type_scalar_size(rt) != 4) {
    return 0;
  }
  *is_signed_out = code_generator_binary_resolved_type_is_signed_integer(rt);
  return 1;
}

static size_t mir_prev_real_insn(const MirFunction *fn, size_t i) {
  while (i > 0) {
    i--;
    if (fn->insns[i].op != MIR_NOP) {
      return i;
    }
  }
  return fn->insn_count;
}

static size_t mir_next_real_insn(const MirFunction *fn, size_t i) {
  for (i++; i < fn->insn_count; i++) {
    if (fn->insns[i].op != MIR_NOP) {
      return i;
    }
  }
  return fn->insn_count;
}

typedef struct {
  int sx;
  int zx;
} MirExtFacts;

static MirExtFacts mir_ext_facts_none(void) {
  MirExtFacts facts = {0, 0};
  return facts;
}

static MirExtFacts mir_ext_facts_of_extend(const MirInst *in) {
  MirExtFacts facts = mir_ext_facts_none();

  if (in->width == 4) {
    facts.sx = in->op == MIR_MOVSX;
    facts.zx = in->op == MIR_MOVZX;
    return facts;
  }
  if (in->width < 4) {
    facts.sx = 1;
    facts.zx = in->op == MIR_MOVZX;
  }
  return facts;
}

static MirExtFacts mir_ext_facts_of_mov(const MirFunction *fn,
                                        const MirInst *in,
                                        const unsigned char *sx32,
                                        const unsigned char *zx32) {
  MirExtFacts facts = mir_ext_facts_none();

  if (in->a.kind == MIR_OPK_VREG) {
    if (in->a.vreg >= 0 && (size_t)in->a.vreg < fn->vreg_count) {
      facts.sx = sx32[in->a.vreg];
      facts.zx = zx32[in->a.vreg];
    }
    return facts;
  }
  if (in->a.kind == MIR_OPK_IMM) {
    facts.sx = in->a.imm >= -2147483648LL && in->a.imm <= 2147483647LL;
    facts.zx = in->a.imm >= 0 && in->a.imm <= 4294967295LL;
    return facts;
  }
  if (in->a.kind == MIR_OPK_MEM && in->width == 4) {
    facts.sx = !in->is_unsigned;
    facts.zx = in->is_unsigned;
    return facts;
  }
  if (in->a.kind == MIR_OPK_MEM && (in->width == 1 || in->width == 2)) {
    facts.sx = 1;
    facts.zx = in->is_unsigned;
  }
  return facts;
}

static MirExtFacts mir_ext_facts_of_return_value(const MirFunction *fn,
                                                 size_t at) {
  MirExtFacts facts = mir_ext_facts_none();
  size_t call = mir_prev_real_insn(fn, at);
  int signed_ret = 0;

  if (call < fn->insn_count &&
      mir_call_returns_canonical_narrow(fn, &fn->insns[call], &signed_ret)) {
    facts.sx = signed_ret;
    facts.zx = !signed_ret;
  }
  return facts;
}

static MirExtFacts mir_ext_facts_of_def(const MirFunction *fn, size_t at,
                                        const unsigned char *sx32,
                                        const unsigned char *zx32) {
  const MirInst *in = &fn->insns[at];

  if (in->is_float) {
    return mir_ext_facts_none();
  }
  if (in->op == MIR_MOVSX || in->op == MIR_MOVZX) {
    return mir_ext_facts_of_extend(in);
  }
  if (in->op == MIR_SETCC) {
    MirExtFacts facts = {1, 1};
    return facts;
  }
  if (in->op == MIR_MOV && in->a.kind == MIR_OPK_PHYS &&
      in->a.phys == BINARY_GP_RAX && at > 0) {
    return mir_ext_facts_of_return_value(fn, at);
  }
  if (in->op == MIR_MOV) {
    return mir_ext_facts_of_mov(fn, in, sx32, zx32);
  }
  return mir_ext_facts_none();
}

static MirExtFacts mir_ext_facts_of_following_extend(const MirFunction *fn,
                                                     size_t at, MirVregId d) {
  MirExtFacts facts = mir_ext_facts_none();
  size_t next = mir_next_real_insn(fn, at);
  const MirInst *nx;

  if (next >= fn->insn_count) {
    return facts;
  }
  nx = &fn->insns[next];
  if ((nx->op == MIR_MOVSX || nx->op == MIR_MOVZX) && nx->width == 4 &&
      !nx->is_float && nx->dst.kind == MIR_OPK_VREG && nx->dst.vreg == d &&
      nx->a.kind == MIR_OPK_VREG && nx->a.vreg == d) {
    facts.sx = nx->op == MIR_MOVSX;
    facts.zx = nx->op == MIR_MOVZX;
  }
  return facts;
}

static void mir_ext_facts_seed_params(const MirFunction *fn,
                                      unsigned char *defined,
                                      unsigned char *sx32,
                                      unsigned char *zx32) {
  for (size_t v = 0; v < fn->vreg_count; v++) {
    if (fn->vregs[v].address_taken || fn->vregs[v].rclass != MIR_RC_GP) {
      sx32[v] = 0;
      zx32[v] = 0;
    }
  }
  for (size_t p = 0; p < fn->param_count; p++) {
    const MirParam *param = &fn->params[p];
    if (param->vreg < 0 || (size_t)param->vreg >= fn->vreg_count) {
      continue;
    }
    defined[param->vreg] = 1;
    if (param->is_float || param->sysv_eightbytes != 0 || param->width != 4) {
      sx32[param->vreg] = 0;
      zx32[param->vreg] = 0;
    } else if (param->is_signed) {
      zx32[param->vreg] = 0;
    } else {
      sx32[param->vreg] = 0;
    }
  }
}

static int mir_ext_facts_round(const MirFunction *fn, unsigned char *defined,
                               unsigned char *sx32, unsigned char *zx32) {
  int changed = 0;

  for (size_t i = 0; i < fn->insn_count; i++) {
    const MirInst *in = &fn->insns[i];
    MirExtFacts facts;
    MirVregId d;

    if (in->op == MIR_NOP || in->dst.kind != MIR_OPK_VREG) {
      continue;
    }
    d = in->dst.vreg;
    if (d < 0 || (size_t)d >= fn->vreg_count) {
      continue;
    }
    defined[d] = 1;
    facts = mir_ext_facts_of_def(fn, i, sx32, zx32);
    if (!facts.sx && !facts.zx) {
      facts = mir_ext_facts_of_following_extend(fn, i, d);
    }
    if (sx32[d] && !facts.sx) {
      sx32[d] = 0;
      changed = 1;
    }
    if (zx32[d] && !facts.zx) {
      zx32[d] = 0;
      changed = 1;
    }
  }
  return changed;
}

static void mir_extension_facts(const MirFunction *fn, unsigned char *sx32,
                                unsigned char *zx32) {
  unsigned char *defined = (unsigned char *)calloc(fn->vreg_count, 1);

  if (!defined) {
    memset(sx32, 0, fn->vreg_count);
    memset(zx32, 0, fn->vreg_count);
    return;
  }
  memset(sx32, 1, fn->vreg_count);
  memset(zx32, 1, fn->vreg_count);
  mir_ext_facts_seed_params(fn, defined, sx32, zx32);
  while (mir_ext_facts_round(fn, defined, sx32, zx32)) {
  }
  for (size_t v = 0; v < fn->vreg_count; v++) {
    if (!defined[v]) {
      sx32[v] = 0;
      zx32[v] = 0;
    }
  }
  free(defined);
}

static void mir_fold_widening_of_canonical(MirFunction *fn) {
  unsigned char *sx32;
  unsigned char *zx32;
  if (fn->vreg_count == 0 || fn->insn_count == 0) {
    return;
  }
  sx32 = (unsigned char *)malloc(fn->vreg_count);
  zx32 = (unsigned char *)malloc(fn->vreg_count);
  if (!sx32 || !zx32) {
    free(sx32);
    free(zx32);
    return;
  }
  mir_extension_facts(fn, sx32, zx32);
  for (size_t i = 0; i < fn->insn_count; i++) {
    MirInst *in = &fn->insns[i];
    const unsigned char *fact;
    if ((in->op != MIR_MOVSX && in->op != MIR_MOVZX) || in->is_float ||
        in->width != 4 || in->dst.kind != MIR_OPK_VREG ||
        in->a.kind != MIR_OPK_VREG || in->dst.vreg == in->a.vreg ||
        in->a.vreg < 0 || (size_t)in->a.vreg >= fn->vreg_count) {
      continue;
    }
    fact = in->op == MIR_MOVSX ? sx32 : zx32;
    if (fact[in->a.vreg]) {
      in->op = MIR_MOV;
      in->width = 8;
      in->is_unsigned = 0;
    }
  }
  free(sx32);
  free(zx32);
}

static void mir_elide_guarded_sext(MirFunction *fn) {
  if (!fn || fn->insn_count == 0) {
    return;
  }
  size_t n = fn->insn_count;
  unsigned char *visited = calloc(n, 1);
  unsigned char *covered = calloc(n, 1);
  unsigned char *guarded_add = calloc(n, 1);
  size_t *stack = malloc(n * sizeof(size_t));
  if (!visited || !covered || !guarded_add || !stack) {
    free(visited);
    free(covered);
    free(guarded_add);
    free(stack);
    return;
  }
  for (size_t g = 0; g < n; g++) {
    const MirInst *guard = &fn->insns[g];
    if (guard->op != MIR_CMPBR ||
        (guard->width != 8 && guard->width != 4) || guard->cc != 0x8D ||
        guard->is_float || guard->a.kind != MIR_OPK_VREG) {
      continue;
    }
    MirVregId A = guard->a.vreg;
    MirVregId B = MIR_VREG_NONE;
    int b_is_mem = 0;
    if (guard->b.kind == MIR_OPK_VREG) {
      B = guard->b.vreg;
      if (A == B) {
        continue;
      }
      if (guard->width == 8 &&
          !mir_vreg_defs_are_sext32(fn, B, guarded_add)) {
        continue;
      }
    } else if (guard->width == 4 && (guard->b.kind == MIR_OPK_MEM ||
                                     guard->b.kind == MIR_OPK_STACKHOME)) {
      b_is_mem = 1;
    } else {
      continue;
    }
    if (!mir_vreg_defs_are_sext32(fn, A, guarded_add)) {
      continue;
    }
    memset(visited, 0, n);
    visited[g] = 1;
    size_t cand_movsx[8];
    size_t cand_add[8];
    unsigned char cand_inplace[8];
    unsigned char cand_weaken[8];
    size_t cand_count = 0;
    size_t sp = 0;
    if (g + 1 < n) {
      stack[sp++] = g + 1;
    }
    while (sp) {
      size_t i = stack[--sp];
      if (i >= n || visited[i]) {
        continue;
      }
      visited[i] = 1;
      MirInst *in = &fn->insns[i];
      if (in->op == MIR_NOP || in->op == MIR_LABEL) {
        if (i + 1 < n) {
          stack[sp++] = i + 1;
        }
        continue;
      }
      if (in->op == MIR_RET || in->op == MIR_CALL) {
        continue;
      }
      if (in->op == MIR_JMP || in->op == MIR_JCC || in->op == MIR_CMPBR) {
        if (in->dst.kind == MIR_OPK_LABEL && in->dst.sym) {
          size_t t = mir_label_index(fn, in->dst.sym);
          if (t != (size_t)-1 && t > g) {
            stack[sp++] = t;
          }
        }
        if (in->op != MIR_JMP && i + 1 < n) {
          stack[sp++] = i + 1;
        }
        continue;
      }
      if (b_is_mem && (in->dst.kind == MIR_OPK_MEM ||
                       in->dst.kind == MIR_OPK_STACKHOME)) {
        continue;
      }
      if (in->dst.kind == MIR_OPK_VREG &&
          (in->dst.vreg == A || (B != MIR_VREG_NONE && in->dst.vreg == B))) {
        if (in->dst.vreg == A && in->op == MIR_ADD && in->width == 8 &&
            !in->is_float && in->a.kind == MIR_OPK_VREG && in->a.vreg == A &&
            in->b.kind == MIR_OPK_IMM && in->b.imm == 1 && cand_count < 8) {
          size_t nx = i + 1;
          while (nx < n && fn->insns[nx].op == MIR_NOP) {
            nx++;
          }
          if (nx < n && fn->insns[nx].op == MIR_MOVSX &&
              fn->insns[nx].width == 4 &&
              fn->insns[nx].dst.kind == MIR_OPK_VREG &&
              fn->insns[nx].dst.vreg == A &&
              fn->insns[nx].a.kind == MIR_OPK_VREG &&
              fn->insns[nx].a.vreg == A) {
            cand_movsx[cand_count] = nx;
            cand_add[cand_count] = i;
            cand_inplace[cand_count] = 1;
            cand_weaken[cand_count] = 0;
            cand_count++;
          }
          continue;
        }
        if (in->dst.vreg == A && in->op == MIR_MOVSX && in->width == 4 &&
            in->a.kind == MIR_OPK_VREG) {
          MirVregId C = in->a.vreg;
          size_t def_at = (size_t)-1;
          size_t use_count = 0;
          int multi_def = 0;
          for (size_t k = 0; k < n; k++) {
            const MirInst *kk = &fn->insns[k];
            if (kk->op == MIR_NOP) {
              continue;
            }
            if (kk->dst.kind == MIR_OPK_VREG && kk->dst.vreg == C) {
              if (def_at != (size_t)-1) {
                multi_def = 1;
                break;
              }
              def_at = k;
            }
            if (k != i &&
                (mir_operand_reads_vreg(&kk->a, C) ||
                 mir_operand_reads_vreg(&kk->b, C) ||
                 (kk->dst.kind == MIR_OPK_MEM &&
                  mir_operand_reads_vreg(&kk->dst, C)))) {
              use_count++;
            }
          }
          if (!multi_def && def_at != (size_t)-1 && use_count == 0 &&
              visited[def_at] && cand_count < 8) {
            MirInst *add = &fn->insns[def_at];
            if (add->op == MIR_ADD && add->width == 8 && !add->is_float &&
                add->dst.kind == MIR_OPK_VREG && add->dst.vreg == C &&
                add->a.kind == MIR_OPK_VREG && add->a.vreg == A &&
                add->b.kind == MIR_OPK_IMM && add->b.imm == 1) {
              int clean = 1;
              for (size_t k = def_at + 1; k < i; k++) {
                const MirInst *kk = &fn->insns[k];
                if (kk->op == MIR_NOP) {
                  continue;
                }
                clean = 0;
                break;
              }
              if (clean) {
                cand_movsx[cand_count] = i;
                cand_add[cand_count] = def_at;
                cand_inplace[cand_count] = 0;
                cand_weaken[cand_count] = 0;
                cand_count++;
              }
            }
          }
          if (!multi_def && def_at != (size_t)-1 && visited[def_at] &&
              cand_count < 8) {
            const MirInst *add = &fn->insns[def_at];
            int already = 0;
            for (size_t q = 0; q < cand_count; q++) {
              if (cand_movsx[q] == i) {
                already = 1;
                break;
              }
            }
            if (!already && add->op == MIR_ADD && add->width == 8 &&
                !add->is_float && add->dst.kind == MIR_OPK_VREG &&
                add->dst.vreg == C && add->a.kind == MIR_OPK_VREG &&
                add->a.vreg == A && add->b.kind == MIR_OPK_IMM &&
                add->b.imm == 1) {
              cand_movsx[cand_count] = i;
              cand_add[cand_count] = def_at;
              cand_inplace[cand_count] = 0;
              cand_weaken[cand_count] = 1;
              cand_count++;
            }
          }
        }
        continue;
      }
      if (i + 1 < n) {
        stack[sp++] = i + 1;
      }
    }
    if (!cand_count) {
      continue;
    }
    memset(covered, 0, n);
    for (size_t c = 0; c < cand_count; c++) {
      if (!mir_sext_site_covered(fn, cand_add[c], g, visited, covered)) {
        continue;
      }

      MirInst *sext = &fn->insns[cand_movsx[c]];
      if (cand_weaken[c]) {
        sext->op = MIR_MOV;
        sext->width = 8;
        sext->is_unsigned = 0;
        guarded_add[cand_add[c]] = 1;
        continue;
      }
      if (!cand_inplace[c]) {
        fn->insns[cand_add[c]].dst = mir_op_vreg(A);
      }
      guarded_add[cand_add[c]] = 1;
      sext->op = MIR_NOP;
      sext->dst = mir_op_none();
      sext->a = mir_op_none();
      sext->b = mir_op_none();
    }
  }
  free(visited);
  free(covered);
  free(guarded_add);
  free(stack);
}

static void mir_fuse_mov_then_extend(MirFunction *fn) {
  if (!fn) {
    return;
  }
  for (size_t i = 1; i < fn->insn_count; i++) {
    MirInst *ext = &fn->insns[i];
    if ((ext->op != MIR_MOVSX && ext->op != MIR_MOVZX) || ext->is_float ||
        ext->dst.kind != MIR_OPK_VREG || ext->a.kind != MIR_OPK_VREG ||
        ext->dst.vreg != ext->a.vreg) {
      continue;
    }
    MirInst *mov = &fn->insns[i - 1];
    if (mov->op != MIR_MOV || mov->is_float || mov->dst.kind != MIR_OPK_VREG ||
        mov->dst.vreg != ext->dst.vreg || mov->a.kind != MIR_OPK_VREG ||
        mov->a.vreg == ext->dst.vreg) {
      continue;
    }
    ext->a.vreg = mov->a.vreg;
    mov->op = MIR_NOP;
  }
}

static void mir_operand_reads_pair(const MirOperand *op, MirVregId out[2]) {
  out[0] = MIR_VREG_NONE;
  out[1] = MIR_VREG_NONE;
  if (!op) {
    return;
  }
  if (op->kind == MIR_OPK_VREG) {
    out[0] = op->vreg;
  } else if (op->kind == MIR_OPK_MEM) {
    out[0] = op->mem.base;
    out[1] = op->mem.index;
  }
}

static int mir_count_vreg_uses_defs(const MirFunction *fn, int **uses_out,
                                    int **defs_out) {
  int *uses = (int *)calloc(fn->vreg_count, sizeof(int));
  int *defs = (int *)calloc(fn->vreg_count, sizeof(int));
  if (!uses || !defs) {
    free(uses);
    free(defs);
    return 0;
  }
  for (size_t i = 0; i < fn->insn_count; i++) {
    const MirInst *in = &fn->insns[i];
    if (in->op == MIR_NOP) {
      continue;
    }
    const MirOperand *ops[3] = {&in->a, &in->b, &in->dst};
    for (int k = 0; k < 3; k++) {
      MirVregId r[2];
      if (ops[k] == &in->dst && in->dst.kind == MIR_OPK_VREG) {
        defs[in->dst.vreg]++;
        continue;
      }
      mir_operand_reads_pair(ops[k], r);
      for (int e = 0; e < 2; e++) {
        if (r[e] >= 0 && (size_t)r[e] < fn->vreg_count) {
          uses[r[e]]++;
        }
      }
    }
  }
  *uses_out = uses;
  *defs_out = defs;
  return 1;
}

static void mir_fuse_extend_then_mov(MirFunction *fn) {
  int *uses = NULL;
  int *defs = NULL;

  if (!fn || fn->insn_count < 2 || fn->vreg_count == 0) {
    return;
  }
  if (!mir_count_vreg_uses_defs(fn, &uses, &defs)) {
    return;
  }

  for (size_t i = 1; i < fn->insn_count; i++) {
    MirInst *mov = &fn->insns[i];
    if (mov->op != MIR_MOV || mov->is_float || mov->width != 8 ||
        mov->dst.kind != MIR_OPK_VREG || mov->a.kind != MIR_OPK_VREG) {
      continue;
    }
    size_t prev = mir_prev_real_insn(fn, i);
    if (prev >= fn->insn_count) {
      continue;
    }
    MirInst *ext = &fn->insns[prev];
    if ((ext->op != MIR_MOVSX && ext->op != MIR_MOVZX) || ext->is_float ||
        ext->dst.kind != MIR_OPK_VREG) {
      continue;
    }
    MirVregId t = ext->dst.vreg;
    MirVregId d = mov->dst.vreg;
    if (mov->a.vreg != t || t == d) {
      continue;
    }
    if (uses[t] != 1 || defs[t] != 1) {
      continue;
    }
    if (fn->vregs[t].address_taken || fn->vregs[d].address_taken ||
        fn->vregs[t].rclass != MIR_RC_GP || fn->vregs[d].rclass != MIR_RC_GP ||
        fn->vregs[t].width != fn->vregs[d].width) {
      continue;
    }
    ext->dst = mov->dst;
    mov->op = MIR_NOP;
    uses[t] = 0;
    defs[t] = 0;
    defs[d]++;
  }

  free(uses);
  free(defs);
}

typedef struct {
  MirInst *shl;
  MirInst *and_op;
  MirInst *br;
  MirVregId count;
  unsigned char cc;
} MirBitTest;

static int mir_bit_test_is_one_shift(const MirInst *shl) {
  return shl->op == MIR_SHL && !shl->is_float && shl->width == 8 &&
         shl->dst.kind == MIR_OPK_VREG && shl->a.kind == MIR_OPK_IMM &&
         shl->a.imm == 1 && shl->b.kind == MIR_OPK_VREG;
}

static int mir_bit_test_is_mask(const MirInst *and_op, MirVregId shifted) {
  return and_op->op == MIR_AND && !and_op->is_float && and_op->width == 8 &&
         and_op->dst.kind == MIR_OPK_VREG && and_op->a.kind == MIR_OPK_VREG &&
         and_op->a.vreg == shifted && and_op->b.kind == MIR_OPK_IMM;
}

static int mir_bit_test_branch_cc(const MirInst *br, MirVregId masked,
                                  unsigned char *cc) {
  if (br->is_float || br->dst.kind != MIR_OPK_LABEL ||
      br->a.kind != MIR_OPK_VREG || br->a.vreg != masked) {
    return 0;
  }
  if (br->op == MIR_CMPBR) {
    if (br->b.kind != MIR_OPK_IMM || br->b.imm != 0) {
      return 0;
    }
  } else if (br->op != MIR_JCC) {
    return 0;
  }
  if (br->cc == 0x84) {
    *cc = 0x83;
    return 1;
  }
  if (br->cc == 0x85) {
    *cc = 0x82;
    return 1;
  }
  return 0;
}

static int mir_bit_test_temps_are_private(const MirFunction *fn,
                                         const int *uses, const int *defs,
                                         MirVregId shifted, MirVregId masked,
                                         MirVregId count) {
  return uses[shifted] == 1 && defs[shifted] == 1 && uses[masked] == 1 &&
         defs[masked] == 1 && !fn->vregs[shifted].address_taken &&
         !fn->vregs[masked].address_taken &&
         fn->vregs[count].rclass == MIR_RC_GP;
}

static int mir_bit_test_match(MirFunction *fn, const int *uses,
                              const int *defs, size_t at, MirBitTest *test) {
  size_t ai;
  size_t bi;
  MirVregId shifted;
  MirVregId masked;

  test->shl = &fn->insns[at];
  if (!mir_bit_test_is_one_shift(test->shl)) {
    return 0;
  }
  ai = mir_next_real_insn(fn, at);
  if (ai >= fn->insn_count) {
    return 0;
  }
  test->and_op = &fn->insns[ai];
  shifted = test->shl->dst.vreg;
  if (!mir_bit_test_is_mask(test->and_op, shifted)) {
    return 0;
  }
  bi = mir_next_real_insn(fn, ai);
  if (bi >= fn->insn_count) {
    return 0;
  }
  test->br = &fn->insns[bi];
  masked = test->and_op->dst.vreg;
  if (!mir_bit_test_branch_cc(test->br, masked, &test->cc)) {
    return 0;
  }
  test->count = test->shl->b.vreg;
  return mir_bit_test_temps_are_private(fn, uses, defs, shifted, masked,
                                        test->count);
}

static int mir_bit_test_rewrite(MirFunction *fn, MirBitTest *test) {
  MirVregId mask_vreg = mir_new_vreg(fn, MIR_RC_GP, 8);
  int64_t mask = test->and_op->b.imm;

  if (mask_vreg == MIR_VREG_NONE) {
    return 0;
  }
  test->shl->op = MIR_MOV;
  test->shl->dst = mir_op_vreg(mask_vreg);
  test->shl->a = mir_op_imm(mask);
  test->shl->b = mir_op_none();
  test->shl->width = 8;
  test->shl->is_unsigned = 0;
  if (mir_iconst_reserve(fn)) {
    mir_iconst_note(fn, mask, mask_vreg);
  }
  test->and_op->op = MIR_NOP;
  test->br->op = MIR_BT;
  test->br->a = mir_op_vreg(mask_vreg);
  test->br->b = mir_op_vreg(test->count);
  test->br->cc = test->cc;
  test->br->width = 8;
  return 1;
}

static void mir_fuse_bit_test_branch(MirFunction *fn) {
  int *uses = NULL;
  int *defs = NULL;

  if (!fn || fn->insn_count < 3 || fn->vreg_count == 0) {
    return;
  }
  if (!mir_count_vreg_uses_defs(fn, &uses, &defs)) {
    return;
  }
  for (size_t i = 0; i < fn->insn_count; i++) {
    MirBitTest test;

    if (!mir_bit_test_match(fn, uses, defs, i, &test)) {
      continue;
    }
    if (!mir_bit_test_rewrite(fn, &test)) {
      break;
    }
  }
  free(uses);
  free(defs);
}

static void mir_fuse_mask_test_branch(MirFunction *fn) {
  int *uses = NULL;
  int *defs = NULL;

  if (!fn || fn->insn_count < 2 || fn->vreg_count == 0 ||
      mtlc_target()->arch != MTLC_TARGET_ARCH_X86_64 ||
      !mir_count_vreg_uses_defs(fn, &uses, &defs)) {
    return;
  }
  for (size_t i = 0; i < fn->insn_count; i++) {
    MirInst *mask = &fn->insns[i];
    size_t next;
    MirInst *br;
    MirVregId held;
    if (mask->op != MIR_AND || mask->dst.kind != MIR_OPK_VREG ||
        mask->a.kind != MIR_OPK_VREG || mask->b.kind != MIR_OPK_IMM ||
        mask->b.imm <= 0 || mask->b.imm > 0x7FFFFFFF || mask->is_float ||
        fn->vregs[mask->a.vreg].rclass != MIR_RC_GP) {
      continue;
    }
    next = mir_next_real_insn(fn, i);
    if (next >= fn->insn_count) {
      continue;
    }
    br = &fn->insns[next];
    held = mask->dst.vreg;
    if (br->a.kind != MIR_OPK_VREG || br->a.vreg != held ||
        (br->cc != 0x84 && br->cc != 0x85) || uses[held] != 1 ||
        defs[held] != 1 || fn->vregs[held].address_taken ||
        !(br->op == MIR_JCC ||
          (br->op == MIR_CMPBR && br->b.kind == MIR_OPK_IMM && br->b.imm == 0))) {
      continue;
    }
    br->op = MIR_JCC;
    br->a = mask->a;
    br->b = mir_op_imm(mask->b.imm);
    br->width = 8;
    mask->op = MIR_NOP;
  }
  free(uses);
  free(defs);
}

static unsigned char mir_float_set_branch_cc(unsigned char set_cc) {
  switch (set_cc) {
  case 0x97: return 0x86;
  case 0x93: return 0x82;
  case 0x94: return 0x85;
  case 0x95: return 0x84;
  default: return 0;
  }
}

static int mir_float_set_step_ok(const MirInst *in) {
  switch (in->op) {
  case MIR_MOV: case MIR_MOVZX: case MIR_MOVSX: case MIR_ADD: case MIR_SUB:
  case MIR_AND: case MIR_OR: case MIR_XOR: case MIR_IMUL: case MIR_NEG:
  case MIR_NOT: case MIR_SHL: case MIR_SHR: case MIR_SAR: case MIR_FADD:
  case MIR_FSUB: case MIR_FMUL: case MIR_FDIV: case MIR_FXOR: case MIR_FSQRT:
  case MIR_CVTSI2F: case MIR_CVTF2SI: case MIR_CVTF2F: case MIR_MOVD_TO_XMM:
  case MIR_MOVD_TO_GP:
    return in->dst.kind == MIR_OPK_VREG;
  default:
    return 0;
  }
}

static int mir_operand_names_vreg(const MirOperand *op, MirVregId v) {
  MirVregId r[2];
  mir_operand_reads_pair(op, r);
  return r[0] == v || r[1] == v;
}

static int mir_float_set_operand_ok(const MirFunction *fn,
                                    const MirOperand *op) {
  return op->kind == MIR_OPK_FIMM ||
         (op->kind == MIR_OPK_VREG && !fn->vregs[op->vreg].address_taken);
}

static void mir_fuse_float_set_branch(MirFunction *fn) {
  int *uses = NULL;
  int *defs = NULL;

  if (!fn || fn->insn_count < 2 || fn->vreg_count == 0 ||
      mtlc_target()->arch != MTLC_TARGET_ARCH_X86_64 ||
      !mir_count_vreg_uses_defs(fn, &uses, &defs)) {
    return;
  }
  for (size_t i = 0; i < fn->insn_count; i++) {
    MirInst *set = &fn->insns[i];
    if (set->op != MIR_FSETCC || set->dst.kind != MIR_OPK_VREG) {
      continue;
    }
    unsigned char cc = mir_float_set_branch_cc(set->cc);
    MirVregId held = set->dst.vreg;
    if (!cc || fn->vregs[held].address_taken ||
        !mir_float_set_operand_ok(fn, &set->a) ||
        !mir_float_set_operand_ok(fn, &set->b)) {
      continue;
    }
    MirInst *widen = NULL;
    MirInst *br = NULL;
    size_t next = i;
    for (int steps = 0; steps < 8; steps++) {
      next = mir_next_real_insn(fn, next);
      if (next >= fn->insn_count) {
        break;
      }
      MirInst *in = &fn->insns[next];
      if (in->op == MIR_JCC) {
        br = in;
        break;
      }
      if (!widen && in->op == MIR_MOVZX && in->dst.kind == MIR_OPK_VREG &&
          in->dst.vreg == held && in->a.kind == MIR_OPK_VREG &&
          in->a.vreg == held) {
        widen = in;
        continue;
      }
      if (!mir_float_set_step_ok(in) || in->dst.vreg == held ||
          mir_operand_names_vreg(&in->a, held) ||
          mir_operand_names_vreg(&in->b, held) ||
          (set->a.kind == MIR_OPK_VREG && in->dst.vreg == set->a.vreg) ||
          (set->b.kind == MIR_OPK_VREG && in->dst.vreg == set->b.vreg)) {
        break;
      }
    }
    if (!br || br->a.kind != MIR_OPK_VREG || br->a.vreg != held ||
        br->b.kind != MIR_OPK_NONE || (br->cc != 0x84 && br->cc != 0x85) ||
        uses[held] != (widen ? 2 : 1)) {
      continue;
    }
    br->op = MIR_FCMPBR;
    br->a = set->a;
    br->b = set->b;
    br->width = set->width;
    br->is_float = set->is_float;
    br->is_unsigned = 0;
    br->cc = br->cc == 0x84 ? cc : (unsigned char)(cc ^ 1);
    set->op = MIR_NOP;
    if (widen) {
      widen->op = MIR_NOP;
    }
  }
  free(uses);
  free(defs);
}

static int mir_setcc_reads_memory(const MirInst *set) {
  const MirOperand *ops[2] = {&set->a, &set->b};
  for (int k = 0; k < 2; k++) {
    MirOperandKind kind = ops[k]->kind;
    if (kind != MIR_OPK_VREG && kind != MIR_OPK_IMM && kind != MIR_OPK_NONE) {
      return 1;
    }
  }
  return 0;
}

static int mir_setcc_reads_vreg(const MirInst *set, MirVregId v) {
  const MirOperand *ops[2] = {&set->a, &set->b};
  for (int k = 0; k < 2; k++) {
    MirVregId r[2];
    mir_operand_reads_pair(ops[k], r);
    if (r[0] == v || r[1] == v) {
      return 1;
    }
  }
  return 0;
}

static int mir_is_inplace_extend(const MirInst *in, MirVregId v) {
  return (in->op == MIR_MOVZX || in->op == MIR_MOVSX) && !in->is_float &&
         in->dst.kind == MIR_OPK_VREG && in->dst.vreg == v &&
         in->a.kind == MIR_OPK_VREG && in->a.vreg == v;
}

static int mir_may_pass_setcc(MirOpcode op) {
  switch (op) {
  case MIR_MOV:
  case MIR_MOVZX:
  case MIR_MOVSX:
  case MIR_LEA:
  case MIR_ADD:
  case MIR_SUB:
  case MIR_AND:
  case MIR_OR:
  case MIR_XOR:
  case MIR_IMUL:
  case MIR_NEG:
  case MIR_NOT:
  case MIR_SHL:
  case MIR_SHR:
  case MIR_SAR:
    return 1;
  default:
    return 0;
  }
}

typedef struct {
  const char *name;
  size_t at;
} MirBranchTarget;

typedef struct {
  MirBranchTarget *list;
  size_t count;
  int built;
  int tables;
} MirBranchTargets;

static int mir_branch_target_order(const void *a, const void *b) {
  const MirBranchTarget *x = (const MirBranchTarget *)a;
  const MirBranchTarget *y = (const MirBranchTarget *)b;
  int by_name = strcmp(x->name, y->name);
  if (by_name != 0) {
    return by_name;
  }
  return x->at < y->at ? -1 : x->at > y->at;
}

static int mir_branch_targets_build(const MirFunction *fn,
                                    MirBranchTargets *t) {
  t->built = 1;
  t->list = (MirBranchTarget *)malloc((fn->insn_count + 1) *
                                      sizeof(MirBranchTarget));
  if (!t->list) {
    return 0;
  }
  for (size_t i = 0; i < fn->insn_count; i++) {
    const MirInst *in = &fn->insns[i];
    if (in->op == MIR_JMP_TABLE) {
      t->tables = 1;
    } else if (mir_op_has(in->op, MIR_OPF_LABEL_BRANCH) &&
               in->dst.kind == MIR_OPK_LABEL && in->dst.sym) {
      t->list[t->count].name = in->dst.sym;
      t->list[t->count].at = i;
      t->count++;
    }
  }
  qsort(t->list, t->count, sizeof(MirBranchTarget), mir_branch_target_order);
  return 1;
}

static int mir_label_entered_within(const MirFunction *fn, const MirInst *in,
                                    size_t lo, size_t hi,
                                    MirBranchTargets *t) {
  MirBranchTarget key;
  size_t first = 0;
  size_t end;
  if (in->dst.kind != MIR_OPK_LABEL || !in->dst.sym ||
      (!t->built && !mir_branch_targets_build(fn, t)) || !t->list ||
      t->tables) {
    return 0;
  }
  key.name = in->dst.sym;
  key.at = 0;
  end = t->count;
  while (first < end) {
    size_t mid = first + (end - first) / 2;
    if (mir_branch_target_order(&t->list[mid], &key) < 0) {
      first = mid + 1;
    } else {
      end = mid;
    }
  }
  for (size_t e = first;
       e < t->count && strcmp(t->list[e].name, key.name) == 0; e++) {
    if (t->list[e].at < lo || t->list[e].at >= hi) {
      return 0;
    }
  }
  return 1;
}

static int mir_leaves_or_joins(const MirInst *in) {
  return in->op == MIR_NOP || in->op == MIR_LABEL || in->op == MIR_JMP ||
         in->op == MIR_RET || in->op == MIR_TRAP ||
         mir_op_has(in->op, MIR_OPF_CONDITIONAL_BRANCH);
}

static int mir_is_bool_test(const MirInst *br) {
  if (br->is_float || br->dst.kind != MIR_OPK_LABEL ||
      br->a.kind != MIR_OPK_VREG || (br->cc != 0x84 && br->cc != 0x85)) {
    return 0;
  }
  return (br->op == MIR_JCC && br->b.kind == MIR_OPK_NONE) ||
         (br->op == MIR_CMPBR && br->b.kind == MIR_OPK_IMM && br->b.imm == 0);
}

static int mir_bool_chain_step(const MirInst *in, MirVregId *v) {
  if (mir_is_inplace_extend(in, *v)) {
    return 1;
  }
  if (in->op == MIR_MOV && !in->is_float && in->dst.kind == MIR_OPK_VREG &&
      in->dst.vreg == *v && in->a.kind == MIR_OPK_VREG) {
    *v = in->a.vreg;
    return 1;
  }
  return 0;
}

static long mir_setcc_for_jcc(const MirFunction *fn, size_t j,
                              MirBranchTargets *targets) {
  MirVregId t = fn->insns[j].a.vreg;
  long at = -1;
  int joined = 0;
  for (size_t k = j; k > 0 && at < 0; k--) {
    const MirInst *in = &fn->insns[k - 1];
    MirVregId was = t;
    if (in->op == MIR_SETCC && !in->is_float && in->dst.kind == MIR_OPK_VREG &&
        in->dst.vreg == t) {
      at = (long)(k - 1);
    } else if (mir_bool_chain_step(in, &t)) {
      if (t != was && joined) {
        return -1;
      }
    } else if (!mir_leaves_or_joins(in) &&
               (!mir_may_pass_setcc(in->op) ||
                (in->dst.kind != MIR_OPK_VREG &&
                 in->dst.kind != MIR_OPK_MEM) ||
                (in->dst.kind == MIR_OPK_VREG && in->dst.vreg == t))) {
      return -1;
    }
    joined |= in->op == MIR_LABEL;
  }
  if (at < 0) {
    return -1;
  }
  const MirInst *set = &fn->insns[at];
  if ((set->cc & 0xF0) != 0x90 || mir_setcc_reads_vreg(set, t)) {
    return -1;
  }
  for (size_t m = (size_t)at + 1; m < j; m++) {
    const MirInst *mid = &fn->insns[m];
    if ((mid->op == MIR_LABEL &&
         !mir_label_entered_within(fn, mid, (size_t)at, j, targets)) ||
        (mid->dst.kind == MIR_OPK_MEM && mir_setcc_reads_memory(set)) ||
        (mid->dst.kind == MIR_OPK_VREG &&
         mir_setcc_reads_vreg(set, mid->dst.vreg))) {
      return -1;
    }
  }
  return at;
}

static int mir_bool_chain(MirFunction *fn, size_t at, size_t j, int *reads,
                          int *writes, const int *other, int check) {
  MirVregId v = fn->insns[j].a.vreg;
  if (!check) {
    reads[v]++;
  } else if (reads[v] != other[v]) {
    return 0;
  }
  for (size_t k = j; k > at + 1; k--) {
    MirInst *in = &fn->insns[k - 1];
    MirVregId was = v;
    if (!mir_bool_chain_step(in, &v)) {
      continue;
    }
    if (!check) {
      writes[was]++;
      reads[v]++;
    } else if (writes[was] != other[fn->vreg_count + was] ||
               reads[v] != other[v] || fn->vregs[v].address_taken) {
      return 0;
    }
  }
  if (!check) {
    writes[v]++;
    return 1;
  }
  if (writes[v] != other[fn->vreg_count + v] || fn->vregs[v].address_taken) {
    return 0;
  }
  return 1;
}

static void mir_bool_chain_nop(MirFunction *fn, size_t at, size_t j,
                               unsigned char *gone) {
  MirVregId v = fn->insns[j].a.vreg;
  gone[v] = 1;
  for (size_t k = j; k > at + 1; k--) {
    if (mir_bool_chain_step(&fn->insns[k - 1], &v)) {
      fn->insns[k - 1].op = MIR_NOP;
      gone[v] = 1;
    }
  }
  fn->insns[at].op = MIR_NOP;
}

static int mir_is_dead_copy(const MirFunction *fn, const MirInst *in,
                            const int *uses) {
  return in->op == MIR_MOV && !in->is_float && in->dst.kind == MIR_OPK_VREG &&
         in->a.kind == MIR_OPK_VREG && uses[in->dst.vreg] == 0 &&
         !fn->vregs[in->dst.vreg].address_taken;
}

static void mir_fuse_setcc_branch(MirFunction *fn) {
  int *uses = NULL;
  int *defs = NULL;
  long *setcc_of = NULL;
  int *reads = NULL;
  int *writes = NULL;
  int *other = NULL;
  unsigned char *gone = NULL;
  MirBranchTargets targets = {NULL, 0, 0, 0};
  size_t n;

  if (!fn || fn->insn_count < 2 || fn->vreg_count == 0 ||
      mtlc_target()->arch != MTLC_TARGET_ARCH_X86_64 ||
      !mir_count_vreg_uses_defs(fn, &uses, &defs)) {
    return;
  }
  n = fn->vreg_count;
  setcc_of = (long *)malloc(fn->insn_count * sizeof(long));
  reads = (int *)calloc(n, sizeof(int));
  writes = (int *)calloc(n, sizeof(int));
  other = (int *)malloc(2 * n * sizeof(int));
  gone = (unsigned char *)calloc(n, 1);
  if (!setcc_of || !reads || !writes || !other || !gone) {
    goto done;
  }
  for (size_t v = 0; v < n; v++) {
    other[v] = uses[v];
    other[n + v] = defs[v];
  }
  for (size_t i = 0; i < fn->insn_count; i++) {
    if (mir_is_dead_copy(fn, &fn->insns[i], uses)) {
      other[fn->insns[i].a.vreg]--;
    }
  }
  for (size_t j = 0; j < fn->insn_count; j++) {
    setcc_of[j] = mir_is_bool_test(&fn->insns[j])
                      ? mir_setcc_for_jcc(fn, j, &targets)
                      : -1;
    if (setcc_of[j] >= 0) {
      mir_bool_chain(fn, (size_t)setcc_of[j], j, reads, writes, NULL, 0);
    }
  }
  for (size_t j = 0; j < fn->insn_count; j++) {
    if (setcc_of[j] >= 0 &&
        !mir_bool_chain(fn, (size_t)setcc_of[j], j, reads, writes, other, 1)) {
      setcc_of[j] = -1;
    }
  }
  for (size_t j = 0; j < fn->insn_count; j++) {
    MirInst *br = &fn->insns[j];
    if (setcc_of[j] < 0) {
      continue;
    }
    MirInst *set = &fn->insns[setcc_of[j]];
    unsigned char cond = (unsigned char)(set->cc & 0x0F);
    mir_bool_chain_nop(fn, (size_t)setcc_of[j], j, gone);
    br->op = MIR_CMPBR;
    br->a = set->a;
    br->b = set->b;
    br->width = set->width;
    br->is_unsigned = set->is_unsigned;
    br->cc = (unsigned char)(0x80 | (br->cc == 0x84 ? cond ^ 1u : cond));
  }
  for (size_t i = 0; i < fn->insn_count; i++) {
    if (mir_is_dead_copy(fn, &fn->insns[i], uses) && gone[fn->insns[i].a.vreg]) {
      fn->insns[i].op = MIR_NOP;
    }
  }
done:
  free(targets.list);
  free(setcc_of);
  free(reads);
  free(writes);
  free(other);
  free(gone);
  free(uses);
  free(defs);
}

static int mir_index_scale_split(long long stride, int *scale,
                                 long long *rest) {
  int s;
  if (stride <= 0) {
    return 0;
  }
  for (s = 8; s >= 2; s >>= 1) {
    long long m;
    if (stride % s != 0) {
      continue;
    }
    m = stride / s;
    if (m == 1 || m == 3 || m == 5 || m == 9) {
      *scale = s;
      *rest = m;
      return 1;
    }
  }
  return 0;
}

static int mir_inst_reads_vreg(const MirInst *in, MirVregId v) {
  const MirOperand *ops[3] = {&in->a, &in->b, &in->dst};
  int k;
  for (k = 0; k < 3; k++) {
    MirVregId r[2];
    int e;
    if (ops[k] == &in->dst && in->dst.kind == MIR_OPK_VREG) {
      continue;
    }
    mir_operand_reads_pair(ops[k], r);
    for (e = 0; e < 2; e++) {
      if (r[e] == v) {
        return 1;
      }
    }
  }
  return 0;
}

typedef struct {
  int *touches;
  int *base_head;
  int *base_next;
} MirLocalAddressIndex;

static MirOperand *mir_inst_operand_at(MirInst *in, int k) {
  return k == 0 ? &in->a : k == 1 ? &in->b : &in->dst;
}

static int mir_operand_touched_vreg(const MirOperand *op) {
  return op->kind == MIR_OPK_VREG ? op->vreg
         : op->kind == MIR_OPK_MEM ? op->mem.index
                                   : MIR_VREG_NONE;
}

static void mir_inst_note_touches(const MirFunction *fn, MirInst *in,
                                  int *touches, int by) {
  for (int k = 0; k < 3; k++) {
    int v = mir_operand_touched_vreg(mir_inst_operand_at(in, k));
    if (v >= 0 && (size_t)v < fn->vreg_count) {
      touches[v] += by;
    }
  }
}

static int mir_local_address_index_build(MirFunction *fn,
                                         MirLocalAddressIndex *index) {
  index->touches = calloc(fn->vreg_count, sizeof(int));
  index->base_head = malloc(fn->vreg_count * sizeof(int));
  index->base_next = malloc(fn->insn_count * 3 * sizeof(int));
  if (!index->touches || !index->base_head || !index->base_next) {
    return 0;
  }
  for (size_t v = 0; v < fn->vreg_count; v++) {
    index->base_head[v] = -1;
  }
  for (size_t i = 0; i < fn->insn_count; i++) {
    MirInst *in = &fn->insns[i];
    if (in->op == MIR_NOP) {
      continue;
    }
    mir_inst_note_touches(fn, in, index->touches, 1);
    for (int k = 0; k < 3; k++) {
      const MirOperand *op = mir_inst_operand_at(in, k);
      if (op->kind == MIR_OPK_MEM && op->mem.base >= 0 &&
          (size_t)op->mem.base < fn->vreg_count) {
        int entry = (int)(i * 3) + k;
        index->base_next[entry] = index->base_head[op->mem.base];
        index->base_head[op->mem.base] = entry;
      }
    }
  }
  return 1;
}

static int mir_rehome_address_bases(MirFunction *fn,
                                    const MirLocalAddressIndex *index,
                                    size_t lea_at, MirVregId addr,
                                    MirVregId local) {
  int folded = 0;
  for (int entry = index->base_head[addr]; entry >= 0;
       entry = index->base_next[entry]) {
    size_t at = (size_t)entry / 3;
    MirInst *in = &fn->insns[at];
    MirOperand *op = mir_inst_operand_at(in, entry % 3);
    if (at == lea_at || in->op == MIR_NOP || op->kind != MIR_OPK_MEM ||
        op->mem.base != addr || op->mem.phys_base_valid ||
        op->mem.frame_home_valid) {
      continue;
    }
    op->mem.base = MIR_VREG_NONE;
    op->mem.frame_home_valid = 1;
    op->mem.frame_home = local;
    folded = 1;
  }
  return folded;
}

static int mir_any_local_address(const MirFunction *fn) {
  for (size_t i = 0; i < fn->insn_count; i++) {
    if (fn->insns[i].op == MIR_LEA_LOCAL) {
      return 1;
    }
  }
  return 0;
}

static void mir_root_local_addresses(MirFunction *fn) {
  if (!fn || fn->insn_count == 0 || fn->vreg_count == 0 ||
      !mir_any_local_address(fn)) {
    return;
  }
  MirLocalAddressIndex index = {0};
  if (mir_local_address_index_build(fn, &index)) {
    for (size_t i = 0; i < fn->insn_count; i++) {
      MirInst *lea = &fn->insns[i];
      if (lea->op != MIR_LEA_LOCAL || lea->dst.kind != MIR_OPK_VREG ||
          lea->a.kind != MIR_OPK_VREG) {
        continue;
      }
      MirVregId addr = lea->dst.vreg;
      MirVregId local = lea->a.vreg;
      if ((size_t)local >= fn->vreg_count || fn->vregs[local].in_register ||
          fn->vregs[addr].address_taken) {
        continue;
      }
      int own = 0;
      for (int k = 0; k < 3; k++) {
        own += mir_operand_touched_vreg(mir_inst_operand_at(lea, k)) == addr;
      }
      if (index.touches[addr] == own &&
          mir_rehome_address_bases(fn, &index, i, addr, local)) {
        mir_inst_note_touches(fn, lea, index.touches, -1);
        lea->op = MIR_NOP;
      }
    }
  }
  free(index.touches);
  free(index.base_head);
  free(index.base_next);
}

static int mir_mem_has_scalable_index(const MirOperand *op, MirVregId idx) {
  return op->kind == MIR_OPK_MEM && op->mem.index == idx && op->mem.scale == 1 &&
         !op->mem.phys_base_valid && op->mem.base != MIR_VREG_NONE &&
         op->mem.base != idx;
}

static int mir_inst_read_count(const MirInst *in, MirVregId v) {
  int count = 0;
  for (int k = 0; k < 3; k++) {
    const MirOperand *op = k == 0 ? &in->a : k == 1 ? &in->b : &in->dst;
    MirVregId r[2];
    if (k == 2 && op->kind == MIR_OPK_VREG) {
      continue;
    }
    mir_operand_reads_pair(op, r);
    count += (r[0] == v) + (r[1] == v);
  }
  return count;
}

static int mir_index_uses_all_scalable(const MirFunction *fn, MirVregId idx,
                                       int uses, size_t from) {
  int found = 0;
  for (size_t n = 0; n < fn->insn_count && found < uses; n++) {
    const MirInst *in = &fn->insns[(from + n) % fn->insn_count];
    if (in->op == MIR_NOP) {
      continue;
    }
    int scalable = mir_mem_has_scalable_index(&in->a, idx) +
                   mir_mem_has_scalable_index(&in->b, idx) +
                   mir_mem_has_scalable_index(&in->dst, idx);
    if (mir_inst_read_count(in, idx) > scalable) {
      return 0;
    }
    found += scalable;
  }
  return found == uses;
}

static int mir_scale_every_index_use(MirFunction *fn, MirVregId idx, int uses,
                                     int scale, size_t from) {
  if (!mir_index_uses_all_scalable(fn, idx, uses, from)) {
    return 0;
  }
  for (size_t u = 0; u < fn->insn_count; u++) {
    MirInst *in = &fn->insns[u];
    if (in->op == MIR_NOP) {
      continue;
    }
    if (mir_mem_has_scalable_index(&in->a, idx)) {
      in->a.mem.scale = scale;
    }
    if (mir_mem_has_scalable_index(&in->b, idx)) {
      in->b.mem.scale = scale;
    }
    if (mir_mem_has_scalable_index(&in->dst, idx)) {
      in->dst.mem.scale = scale;
    }
  }
  return 1;
}

static MirOperand *mir_inst_mem_based_on(MirInst *in, MirVregId addr) {
  MirOperand *ops[3] = {&in->a, &in->b, &in->dst};
  for (int k = 0; k < 3; k++) {
    if (ops[k]->kind == MIR_OPK_MEM && ops[k]->mem.base == addr) {
      return ops[k];
    }
  }
  return NULL;
}

static int mir_inst_takes_indexed_mem(MirInst *in, MirVregId addr) {
  MirOperand *mem = mir_inst_mem_based_on(in, addr);
  return mem && (in->op == MIR_MOV || in->op == MIR_LEA) &&
         mir_inst_read_count(in, addr) == 1 &&
         mem->mem.index == MIR_VREG_NONE && !mem->mem.phys_base_valid &&
         !mem->mem.frame_home_valid;
}

static int mir_inst_ends_straight_line(const MirInst *in) {
  return in->op == MIR_LABEL || in->op == MIR_RET || in->op == MIR_JMP_TABLE ||
         in->op == MIR_INLINE_ASM || mir_op_has(in->op, MIR_OPF_LABEL_BRANCH);
}

static int mir_inst_writes_vreg(const MirInst *in, MirVregId v) {
  return in->dst.kind == MIR_OPK_VREG && in->dst.vreg == v;
}

static size_t mir_scaled_term_def(const MirFunction *fn, size_t add_at,
                                  MirVregId term) {
  for (size_t i = add_at; i > 0; i--) {
    const MirInst *in = &fn->insns[i - 1];
    if (in->op == MIR_NOP) {
      continue;
    }
    if (mir_inst_ends_straight_line(in)) {
      break;
    }
    if (!mir_inst_writes_vreg(in, term)) {
      continue;
    }
    if (in->op == MIR_SHL && in->width == 8 && in->a.kind == MIR_OPK_VREG &&
        in->a.vreg != term && in->b.kind == MIR_OPK_IMM && in->b.imm >= 1 &&
        in->b.imm <= 3) {
      return i - 1;
    }
    break;
  }
  return (size_t)-1;
}

static int mir_vreg_written_between(const MirFunction *fn, size_t from,
                                    size_t to, MirVregId v) {
  for (size_t i = from; i < to; i++) {
    if (fn->insns[i].op != MIR_NOP && mir_inst_writes_vreg(&fn->insns[i], v)) {
      return 1;
    }
  }
  return 0;
}

static size_t mir_indexed_address_last_use(MirFunction *fn, size_t add_at,
                                           MirVregId base, MirVregId index,
                                           int uses) {
  MirVregId addr = fn->insns[add_at].dst.vreg;
  int found = 0;
  for (size_t i = add_at + 1; i < fn->insn_count; i++) {
    MirInst *in = &fn->insns[i];
    if (in->op == MIR_NOP) {
      continue;
    }
    if (mir_inst_ends_straight_line(in)) {
      break;
    }
    if (mir_inst_reads_vreg(in, addr)) {
      if (!mir_inst_takes_indexed_mem(in, addr)) {
        break;
      }
      if (++found == uses) {
        return i;
      }
    }
    if (mir_inst_writes_vreg(in, base) || mir_inst_writes_vreg(in, index)) {
      break;
    }
  }
  return (size_t)-1;
}

static void mir_index_every_use(MirFunction *fn, size_t add_at, size_t last,
                                MirVregId base, MirVregId index, int scale) {
  MirVregId addr = fn->insns[add_at].dst.vreg;
  for (size_t i = add_at + 1; i <= last; i++) {
    MirOperand *mem =
        fn->insns[i].op == MIR_NOP ? NULL : mir_inst_mem_based_on(&fn->insns[i], addr);
    if (mem) {
      mem->mem.base = base;
      mem->mem.index = index;
      mem->mem.scale = scale;
    }
  }
}

static void mir_fold_indexed_address_at(MirFunction *fn, size_t at,
                                        const int *uses, const int *defs) {
  MirInst *add = &fn->insns[at];
  if (add->op != MIR_ADD || add->is_float || add->width != 8 ||
      add->dst.kind != MIR_OPK_VREG || add->a.kind != MIR_OPK_VREG ||
      add->b.kind != MIR_OPK_VREG || defs[add->dst.vreg] != 1 ||
      uses[add->dst.vreg] < 1 || fn->vregs[add->dst.vreg].address_taken ||
      add->dst.vreg == add->a.vreg || add->dst.vreg == add->b.vreg) {
    return;
  }
  for (int side = 0; side < 2; side++) {
    MirVregId term = side ? add->a.vreg : add->b.vreg;
    MirVregId base = side ? add->b.vreg : add->a.vreg;
    size_t shl_at;
    size_t last;
    MirVregId index;
    if (term == base || defs[term] != 1 || uses[term] != 1) {
      continue;
    }
    shl_at = mir_scaled_term_def(fn, at, term);
    if (shl_at == (size_t)-1) {
      continue;
    }
    index = fn->insns[shl_at].a.vreg;
    if (index == add->dst.vreg ||
        mir_vreg_written_between(fn, shl_at + 1, at, index)) {
      continue;
    }
    last = mir_indexed_address_last_use(fn, at, base, index,
                                        uses[add->dst.vreg]);
    if (last == (size_t)-1) {
      continue;
    }
    mir_index_every_use(fn, at, last, base, index,
                        1 << (int)fn->insns[shl_at].b.imm);
    fn->insns[shl_at].op = MIR_NOP;
    add->op = MIR_NOP;
    return;
  }
}

static void mir_fold_indexed_address(MirFunction *fn) {
  int *uses = NULL;
  int *defs = NULL;
  if (!fn || fn->insn_count < 3 || fn->vreg_count == 0 ||
      !mir_count_vreg_uses_defs(fn, &uses, &defs)) {
    return;
  }
  for (size_t i = 1; i < fn->insn_count; i++) {
    mir_fold_indexed_address_at(fn, i, uses, defs);
  }
  free(uses);
  free(defs);
}

static void mir_fold_index_scale(MirFunction *fn) {
  int *uses = NULL;
  int *defs = NULL;
  size_t i;
  if (!fn || fn->insn_count < 2 || fn->vreg_count == 0) {
    return;
  }
  if (!mir_count_vreg_uses_defs(fn, &uses, &defs)) {
    return;
  }
  for (i = 0; i < fn->insn_count; i++) {
    MirInst *mul = &fn->insns[i];
    MirVregId idx;
    MirVregId source;
    int scale = 0;
    long long rest = 0;
    MirOperand *mem = NULL;
    int source_clobbered = 0;
    size_t u;
    if (mul->op != MIR_IMUL || mul->is_float || mul->width != 8 ||
        mul->dst.kind != MIR_OPK_VREG || mul->a.kind != MIR_OPK_VREG ||
        mul->b.kind != MIR_OPK_IMM) {
      continue;
    }
    idx = mul->dst.vreg;
    source = mul->a.vreg;
    if (idx == source || uses[idx] < 1 || defs[idx] != 1 ||
        fn->vregs[idx].address_taken) {
      continue;
    }
    if (!mir_index_scale_split(mul->b.imm, &scale, &rest)) {
      continue;
    }
    if (uses[idx] > 1) {
      if (mir_scale_every_index_use(fn, idx, uses[idx], scale, i)) {
        mul->b.imm = rest;
      }
      continue;
    }
    for (u = i + 1; u < fn->insn_count; u++) {
      MirInst *in = &fn->insns[u];
      if (in->op == MIR_NOP) {
        continue;
      }
      if (in->a.kind == MIR_OPK_MEM && in->a.mem.index == idx) {
        mem = &in->a;
      } else if (in->dst.kind == MIR_OPK_MEM && in->dst.mem.index == idx) {
        mem = &in->dst;
      }
      if (mem) {
        break;
      }
      if (mir_inst_reads_vreg(in, idx)) {
        break;
      }
      if (in->dst.kind == MIR_OPK_VREG && in->dst.vreg == source) {
        source_clobbered = 1;
      }
    }
    if (!mem || mem->mem.scale != 1 || mem->mem.phys_base_valid ||
        mem->mem.base == MIR_VREG_NONE || mem->mem.base == idx) {
      continue;
    }
    if (rest == 1) {
      if (source_clobbered) {
        continue;
      }
      mem->mem.index = source;
      mem->mem.scale = scale;
      mul->op = MIR_NOP;
      uses[source]++;
      uses[idx] = 0;
      continue;
    }
    mem->mem.scale = scale;
    mul->b.imm = rest;
  }
  free(uses);
  free(defs);
}

static void mir_fold_address_offsets(MirFunction *fn) {
  if (!fn || fn->insn_count < 2 || fn->vreg_count == 0) {
    return;
  }
  int *uses = (int *)calloc(fn->vreg_count, sizeof(int));
  int *defs = (int *)calloc(fn->vreg_count, sizeof(int));
  if (!uses || !defs) {
    free(uses);
    free(defs);
    return;
  }
  for (size_t i = 0; i < fn->insn_count; i++) {
    const MirInst *in = &fn->insns[i];
    if (in->op == MIR_NOP) {
      continue;
    }
    const MirOperand *ops[3] = {&in->a, &in->b, &in->dst};
    for (int k = 0; k < 3; k++) {
      MirVregId r[2];
      if (ops[k] == &in->dst && in->dst.kind == MIR_OPK_VREG) {
        defs[in->dst.vreg]++;
        continue;
      }
      mir_operand_reads_pair(ops[k], r);
      for (int e = 0; e < 2; e++) {
        if (r[e] >= 0 && (size_t)r[e] < fn->vreg_count) {
          uses[r[e]]++;
        }
      }
    }
  }

  for (size_t i = 0; i < fn->insn_count; i++) {
    MirInst *add = &fn->insns[i];
    if (add->op != MIR_ADD || add->is_float || add->width != 8 ||
        add->dst.kind != MIR_OPK_VREG || add->a.kind != MIR_OPK_VREG ||
        add->b.kind != MIR_OPK_IMM) {
      continue;
    }
    MirVregId addr = add->dst.vreg;
    if (addr == add->a.vreg || uses[addr] != 1 || defs[addr] != 1 ||
        fn->vregs[addr].address_taken) {
      continue;
    }
    if (add->b.imm < INT32_MIN / 2 || add->b.imm > INT32_MAX / 2) {
      continue;
    }
    MirVregId cur = addr;
    size_t u = i;
    size_t chain[4];
    size_t chain_n = 0;
    MirOperand *mem = NULL;
    for (;;) {
      u++;
      while (u < fn->insn_count && fn->insns[u].op == MIR_NOP) {
        u++;
      }
      if (u >= fn->insn_count) {
        break;
      }
      MirInst *use = &fn->insns[u];
      if (use->a.kind == MIR_OPK_MEM && use->a.mem.base == cur) {
        mem = &use->a;
      } else if (use->dst.kind == MIR_OPK_MEM && use->dst.mem.base == cur) {
        mem = &use->dst;
      }
      if (mem) {
        break;
      }
      if (chain_n < 4 && use->op == MIR_MOV && use->dst.kind == MIR_OPK_VREG &&
          use->a.kind == MIR_OPK_VREG && use->a.vreg == cur &&
          use->b.kind == MIR_OPK_NONE && uses[cur] == 1 &&
          defs[use->dst.vreg] == 1 && !fn->vregs[use->dst.vreg].address_taken) {
        chain[chain_n++] = u;
        cur = use->dst.vreg;
        continue;
      }
      break;
    }
    if (!mem || uses[cur] != 1 || mem->mem.index == cur ||
        mem->mem.phys_base_valid ||
        (fn->insns[u].is_float && mem->mem.index != MIR_VREG_NONE)) {
      continue;
    }
    long long disp = (long long)mem->mem.disp + add->b.imm;
    if (disp < INT32_MIN || disp > INT32_MAX) {
      continue;
    }
    mem->mem.base = add->a.vreg;
    mem->mem.disp = (int)disp;
    add->op = MIR_NOP;
    for (size_t c = 0; c < chain_n; c++) {
      fn->insns[chain[c]].op = MIR_NOP;
    }
    uses[add->a.vreg]++;
    uses[addr] = 0;
  }

  free(uses);
  free(defs);
}

#define MIR_LOAD_TABLE_MAX 12

typedef struct {
  int def;
  MirVregId dst;
  MirMem mem;
  int width;
  int is_unsigned;
  int is_float;
} MirAvailableLoad;

static int mir_is_plain_load(const MirInst *in) {
  return in->op == MIR_MOV && in->a.kind == MIR_OPK_MEM &&
         in->dst.kind == MIR_OPK_VREG;
}

static int mir_mem_same(const MirMem *a, const MirMem *b) {
  return a->base == b->base && a->index == b->index && a->scale == b->scale &&
         a->disp == b->disp && a->phys_base_valid == b->phys_base_valid &&
         a->phys_base == b->phys_base;
}

static int mir_clobbers_memory(const MirInst *in) {
  if (in->dst.kind == MIR_OPK_MEM) {
    return 1;
  }
  switch (in->op) {
  case MIR_CALL:
  case MIR_CALL_INDIRECT:
  case MIR_TRAP:
  case MIR_STORE_GLOBAL:
  case MIR_STORE_OUTARG:
    return 1;
  default:
    return mir_op_is_inline_kernel(in->op) || mir_op_has(in->op, MIR_OPF_ORDERS_MEMORY);
  }
}

static size_t mir_load_table_intersect(MirAvailableLoad *dst, size_t dst_n,
                                       const MirAvailableLoad *keep,
                                       size_t keep_n) {
  size_t n = 0;
  for (size_t a = 0; a < dst_n; a++) {
    for (size_t b = 0; b < keep_n; b++) {
      if (dst[a].dst == keep[b].dst && dst[a].width == keep[b].width &&
          dst[a].is_unsigned == keep[b].is_unsigned &&
          dst[a].is_float == keep[b].is_float &&
          mir_mem_same(&dst[a].mem, &keep[b].mem)) {
        dst[n++] = dst[a];
        break;
      }
    }
  }
  return n;
}

static int mir_insn_defines_label(const MirInst *in, const char *name) {
  return in->op == MIR_LABEL && in->dst.kind == MIR_OPK_LABEL && in->dst.sym &&
         strcmp(in->dst.sym, name) == 0;
}

typedef struct {
  int *pred_hi;
  int *label_ord;
  MirAvailableLoad *snap;
  size_t *snap_n;
  char *snap_seen;
  size_t label_count;
} MirCseState;

static int mir_cse_is_branch(MirOpcode op) {
  return op == MIR_JMP || op == MIR_JCC || op == MIR_CMPBR || op == MIR_BT ||
         op == MIR_FCMPBR;
}

static int mir_cse_snapshots_at(MirOpcode op) {
  return op == MIR_JMP || op == MIR_JCC || op == MIR_CMPBR ||
         op == MIR_FCMPBR;
}

static size_t mir_cse_find_label(const MirFunction *fn, size_t from,
                                 const char *sym) {
  size_t first = mir_label_index(fn, sym);
  if (first == (size_t)-1) {
    return fn->insn_count;
  }
  if (first >= from) {
    return first;
  }
  for (size_t d = from; d < fn->insn_count; d++) {
    if (mir_insn_defines_label(&fn->insns[d], sym)) {
      return d;
    }
  }
  return fn->insn_count;
}

static void mir_cse_state_free(MirCseState *state) {
  free(state->pred_hi);
  free(state->label_ord);
  free(state->snap);
  free(state->snap_n);
  free(state->snap_seen);
}

static void mir_cse_state_drop_snapshots(MirCseState *state) {
  free(state->snap);
  free(state->snap_n);
  free(state->snap_seen);
  state->snap = NULL;
  state->snap_n = NULL;
  state->snap_seen = NULL;
}

static void mir_cse_number_labels(const MirFunction *fn,
                                  MirCseState *state) {
  state->label_count = 0;
  for (size_t i = 0; i < fn->insn_count; i++) {
    state->pred_hi[i] = -1;
    state->label_ord[i] =
        (fn->insns[i].op == MIR_LABEL) ? (int)state->label_count++ : -1;
  }
}

static void mir_cse_note_predecessors(const MirFunction *fn,
                                      MirCseState *state) {
  for (size_t b = 0; b < fn->insn_count; b++) {
    const MirInst *in = &fn->insns[b];
    size_t target;

    if (!mir_cse_is_branch(in->op) || in->dst.kind != MIR_OPK_LABEL ||
        !in->dst.sym) {
      continue;
    }
    target = mir_cse_find_label(fn, 0, in->dst.sym);
    if (target < fn->insn_count && (int)b > state->pred_hi[target]) {
      state->pred_hi[target] = (int)b;
    }
  }
}

static int mir_cse_state_init(const MirFunction *fn, MirCseState *state) {
  memset(state, 0, sizeof(*state));
  state->pred_hi = (int *)malloc(fn->insn_count * sizeof(int));
  state->label_ord = (int *)malloc(fn->insn_count * sizeof(int));
  if (!state->pred_hi || !state->label_ord) {
    mir_cse_state_free(state);
    return 0;
  }
  mir_cse_number_labels(fn, state);
  mir_cse_note_predecessors(fn, state);
  if (state->label_count == 0 || state->label_count > 1024) {
    return 1;
  }
  state->snap = (MirAvailableLoad *)malloc(
      state->label_count * MIR_LOAD_TABLE_MAX * sizeof(MirAvailableLoad));
  state->snap_n = (size_t *)calloc(state->label_count, sizeof(size_t));
  state->snap_seen = (char *)calloc(state->label_count, 1);
  if (!state->snap || !state->snap_n || !state->snap_seen) {
    mir_cse_state_drop_snapshots(state);
  }
  return 1;
}

static void mir_cse_snapshot_target(const MirFunction *fn, MirCseState *state,
                                    size_t at, const MirAvailableLoad *table,
                                    size_t table_n) {
  const MirInst *in = &fn->insns[at];
  size_t target;
  MirAvailableLoad *slot;
  int o;

  if (!state->snap || !mir_cse_snapshots_at(in->op) ||
      in->dst.kind != MIR_OPK_LABEL || !in->dst.sym) {
    return;
  }
  target = mir_cse_find_label(fn, at + 1, in->dst.sym);
  if (target >= fn->insn_count) {
    return;
  }
  o = state->label_ord[target];
  slot = state->snap + (size_t)o * MIR_LOAD_TABLE_MAX;
  if (!state->snap_seen[o]) {
    memcpy(slot, table, table_n * sizeof(MirAvailableLoad));
    state->snap_n[o] = table_n;
    state->snap_seen[o] = 1;
    return;
  }
  state->snap_n[o] =
      mir_load_table_intersect(slot, state->snap_n[o], table, table_n);
}

static size_t mir_cse_table_at_label(const MirFunction *fn,
                                     const MirCseState *state, size_t at,
                                     MirAvailableLoad *table,
                                     size_t table_n) {
  int o = state->label_ord[at];
  const MirAvailableLoad *slot;
  size_t prev;

  if (state->pred_hi[at] >= (int)at) {
    return 0;
  }
  if (state->pred_hi[at] < 0) {
    return table_n;
  }
  if (!state->snap || !state->snap_seen[o]) {
    return 0;
  }
  slot = state->snap + (size_t)o * MIR_LOAD_TABLE_MAX;
  prev = mir_prev_real_insn(fn, at);
  if (prev < fn->insn_count && fn->insns[prev].op != MIR_JMP &&
      fn->insns[prev].op != MIR_RET) {
    return mir_load_table_intersect(table, table_n, slot, state->snap_n[o]);
  }
  memcpy(table, slot, state->snap_n[o] * sizeof(MirAvailableLoad));
  return state->snap_n[o];
}

static void mir_cse_reuse_load(MirInst *in, const MirAvailableLoad *table,
                               size_t table_n) {
  for (size_t e = 0; e < table_n; e++) {
    if (table[e].width == in->width &&
        table[e].is_unsigned == in->is_unsigned &&
        table[e].is_float == in->is_float && table[e].dst != in->dst.vreg &&
        mir_mem_same(&table[e].mem, &in->a.mem)) {
      in->a = mir_op_vreg(table[e].dst);
      in->b = mir_op_none();
      return;
    }
  }
}

static size_t mir_cse_drop_entries_using(MirVregId written,
                                         MirAvailableLoad *table,
                                         size_t table_n) {
  size_t keep = 0;

  for (size_t e = 0; e < table_n; e++) {
    if (table[e].dst != written && table[e].mem.base != written &&
        table[e].mem.index != written) {
      table[keep++] = table[e];
    }
  }
  return keep;
}

static size_t mir_cse_record_load(const MirInst *in, size_t at,
                                  MirAvailableLoad *table, size_t table_n) {
  if (table_n >= MIR_LOAD_TABLE_MAX || in->a.mem.base == in->dst.vreg ||
      in->a.mem.index == in->dst.vreg) {
    return table_n;
  }
  table[table_n].def = (int)at;
  table[table_n].dst = in->dst.vreg;
  table[table_n].mem = in->a.mem;
  table[table_n].width = in->width;
  table[table_n].is_unsigned = in->is_unsigned;
  table[table_n].is_float = in->is_float;
  return table_n + 1;
}

static size_t mir_previous_insn(const MirFunction *fn, size_t i) {
  while (i > 0 && fn->insns[i - 1].op == MIR_NOP) {
    i--;
  }
  return i;
}

static void mir_fuse_load_then_float_move(MirFunction *fn) {
  int *uses = NULL;
  int *defs = NULL;
  if (!fn || !mir_count_vreg_uses_defs(fn, &uses, &defs)) {
    return;
  }
  for (size_t i = 1; i < fn->insn_count; i++) {
    MirInst *move = &fn->insns[i];
    if (move->op != MIR_MOVD_TO_XMM || move->dst.kind != MIR_OPK_VREG ||
        move->a.kind != MIR_OPK_VREG ||
        (move->width != 4 && move->width != 8)) {
      continue;
    }
    MirVregId bits = move->a.vreg;
    size_t j = mir_previous_insn(fn, i);
    size_t copies = 0;
    MirInst *load = NULL;
    while (j > 0 && uses[bits] == 1 && defs[bits] == 1) {
      MirInst *prev = &fn->insns[j - 1];
      if ((prev->op != MIR_MOV && prev->op != MIR_MOVSX &&
           prev->op != MIR_MOVZX) ||
          prev->is_float || prev->dst.kind != MIR_OPK_VREG ||
          prev->dst.vreg != bits || prev->width != move->width) {
        break;
      }
      if (prev->a.kind == MIR_OPK_MEM) {
        load = prev;
        break;
      }
      if (prev->a.kind != MIR_OPK_VREG || copies == 4) {
        break;
      }
      bits = prev->a.vreg;
      copies++;
      j = mir_previous_insn(fn, j - 1);
    }
    if (!load) {
      continue;
    }
    for (size_t k = mir_previous_insn(fn, i); copies > 0; copies--) {
      fn->insns[k - 1].op = MIR_NOP;
      k = mir_previous_insn(fn, k - 1);
    }
    load->op = MIR_MOV;
    load->dst = move->dst;
    load->is_float = 1;
    load->is_unsigned = 0;
    move->op = MIR_NOP;
  }
  free(uses);
  free(defs);
}

static void mir_cse_loads(MirFunction *fn) {
  MirCseState state;
  MirAvailableLoad table[MIR_LOAD_TABLE_MAX];
  size_t table_n = 0;

  if (!fn || fn->insn_count < 2) {
    return;
  }
  if (!mir_cse_state_init(fn, &state)) {
    return;
  }
  for (size_t i = 0; i < fn->insn_count; i++) {
    MirInst *in = &fn->insns[i];

    if (in->op == MIR_NOP) {
      continue;
    }
    if (mir_clobbers_memory(in)) {
      table_n = 0;
      continue;
    }
    mir_cse_snapshot_target(fn, &state, i, table, table_n);
    if (in->op == MIR_LABEL) {
      table_n = mir_cse_table_at_label(fn, &state, i, table, table_n);
      continue;
    }
    if (mir_is_plain_load(in)) {
      mir_cse_reuse_load(in, table, table_n);
    }
    if (in->dst.kind == MIR_OPK_VREG) {
      table_n = mir_cse_drop_entries_using(in->dst.vreg, table, table_n);
    }
    if (mir_is_plain_load(in) && in->a.kind == MIR_OPK_MEM) {
      table_n = mir_cse_record_load(in, i, table, table_n);
    }
  }
  mir_cse_state_free(&state);
}

#define MIR_SLP_MAX_NODES 24

typedef struct {
  MirVregId lo;
  MirVregId hi;
  size_t lo_at;
  size_t hi_at;
  MirVregId pair;
  int kind;
  MirOpcode op;
  int child_a;
  int child_b;
  int keep_originals;
} MirSlpNode;

typedef struct {
  MirFunction *fn;
  const int *def_count;
  const size_t *def_at;
  const int *use_count;
  MirSlpNode nodes[MIR_SLP_MAX_NODES];
  int node_count;
  size_t region_lo;
  size_t region_hi;
} MirSlpGraph;

static int mir_slp_region_ok(const MirFunction *fn, size_t lo, size_t hi) {
  for (size_t i = lo; i <= hi; i++) {
    if (mir_op_has(fn->insns[i].op, MIR_OPF_ORDERS_MEMORY)) {
      return 0;
    }
    switch (fn->insns[i].op) {
    case MIR_LABEL:
    case MIR_JMP:
    case MIR_JCC:
    case MIR_CMPBR:
    case MIR_FCMPBR:
    case MIR_CALL:
    case MIR_CALL_INDIRECT:
    case MIR_RET:
      return 0;
    default:
      break;
    }
  }
  return 1;
}

static int mir_slp_is_f64_load(const MirInst *in) {
  return in->op == MIR_MOV && in->is_float && in->width == 8 &&
         in->a.kind == MIR_OPK_MEM && in->a.mem.index == MIR_VREG_NONE &&
         in->dst.kind == MIR_OPK_VREG;
}

static int mir_slp_is_f64_store(const MirInst *in) {
  return in->op == MIR_MOV && in->is_float && in->width == 8 &&
         in->dst.kind == MIR_OPK_MEM && in->dst.mem.index == MIR_VREG_NONE &&
         in->a.kind == MIR_OPK_VREG;
}

static int mir_slp_is_f64_binop(const MirInst *in) {
  return (in->op == MIR_FADD || in->op == MIR_FSUB || in->op == MIR_FMUL ||
          in->op == MIR_FDIV) &&
         in->width == 8 && in->dst.kind == MIR_OPK_VREG &&
         in->a.kind == MIR_OPK_VREG && in->b.kind == MIR_OPK_VREG;
}

static int mir_slp_same_base(const MirFunction *fn, const int *def_count,
                             const size_t *def_at, MirVregId a, MirVregId b,
                             int depth);
static int mir_slp_mem_disjoint(const MirFunction *fn, const int *def_count,
                                const size_t *def_at, const MirOperand *acc,
                                MirVregId base, int disp, int depth);

static int mir_slp_operand_equal(const MirFunction *fn, const int *def_count,
                                 const size_t *def_at, const MirOperand *x,
                                 const MirOperand *y, int depth) {
  if (x->kind != y->kind) {
    return 0;
  }
  switch (x->kind) {
  case MIR_OPK_VREG:
    return mir_slp_same_base(fn, def_count, def_at, x->vreg, y->vreg, depth);
  case MIR_OPK_IMM:
    return x->imm == y->imm;
  case MIR_OPK_NONE:
    return 1;
  default:
    return 0;
  }
}

static int mir_slp_same_base(const MirFunction *fn, const int *def_count,
                             const size_t *def_at, MirVregId a, MirVregId b,
                             int depth) {
  if (a == b) {
    return 1;
  }
  if (depth > 4 || a == MIR_VREG_NONE || b == MIR_VREG_NONE ||
      (size_t)a >= fn->vreg_count || (size_t)b >= fn->vreg_count ||
      def_count[a] != 1 || def_count[b] != 1) {
    return 0;
  }
  const MirInst *da = &fn->insns[def_at[a]];
  const MirInst *db = &fn->insns[def_at[b]];
  if (da->op != db->op || da->width != db->width ||
      da->is_float != db->is_float) {
    return 0;
  }
  switch (da->op) {
  case MIR_MOV:
    if (da->a.kind == MIR_OPK_VREG && db->a.kind == MIR_OPK_VREG) {
      return mir_slp_same_base(fn, def_count, def_at, da->a.vreg, db->a.vreg,
                               depth + 1);
    }
    if (da->a.kind == MIR_OPK_MEM && db->a.kind == MIR_OPK_MEM &&
        da->a.mem.index == MIR_VREG_NONE && db->a.mem.index == MIR_VREG_NONE &&
        da->a.mem.disp == db->a.mem.disp &&
        mir_slp_same_base(fn, def_count, def_at, da->a.mem.base,
                          db->a.mem.base, depth + 1)) {
      size_t lo_at = def_at[a] < def_at[b] ? def_at[a] : def_at[b];
      size_t hi_at = def_at[a] < def_at[b] ? def_at[b] : def_at[a];
      for (size_t i = lo_at + 1; i < hi_at; i++) {
        const MirInst *in = &fn->insns[i];
        if (mir_op_has(in->op, MIR_OPF_ORDERS_MEMORY)) {
          return 0;
        }
        switch (in->op) {
        case MIR_LABEL:
        case MIR_JMP:
        case MIR_JCC:
        case MIR_CMPBR:
        case MIR_FCMPBR:
        case MIR_CALL:
        case MIR_CALL_INDIRECT:
        case MIR_RET:
          return 0;
        default:
          break;
        }
        if (in->dst.kind == MIR_OPK_MEM &&
            !mir_slp_mem_disjoint(fn, def_count, def_at, &in->dst,
                                  da->a.mem.base, da->a.mem.disp,
                                  depth + 1)) {
          return 0;
        }
      }
      return 1;
    }
    return 0;
  case MIR_ADD:
  case MIR_SHL:
  case MIR_IMUL:
  case MIR_LEA:
    return mir_slp_operand_equal(fn, def_count, def_at, &da->a, &db->a,
                                 depth + 1) &&
           mir_slp_operand_equal(fn, def_count, def_at, &da->b, &db->b,
                                 depth + 1);
  default:
    return 0;
  }
}

static void mir_slp_resolve_addr(const MirFunction *fn, const int *def_count,
                                 const size_t *def_at, MirVregId base,
                                 int disp, MirVregId *root_out, int *disp_out);

static int mir_slp_mem_disjoint(const MirFunction *fn, const int *def_count,
                                const size_t *def_at, const MirOperand *acc,
                                MirVregId base, int disp, int depth) {
  MirVregId acc_root, base_root;
  int acc_disp, base_disp;
  if (depth > 6 || acc->mem.index != MIR_VREG_NONE) {
    return 0;
  }
  mir_slp_resolve_addr(fn, def_count, def_at, acc->mem.base, acc->mem.disp,
                       &acc_root, &acc_disp);
  mir_slp_resolve_addr(fn, def_count, def_at, base, disp, &base_root,
                       &base_disp);
  if (!mir_slp_same_base(fn, def_count, def_at, acc_root, base_root, depth)) {
    return 0;
  }
  return acc_disp + 8 <= base_disp || base_disp + 8 <= acc_disp;
}

static int mir_slp_can_cross(const MirFunction *fn, const int *def_count,
                             const size_t *def_at, size_t from, size_t to,
                             MirVregId base, int disp, size_t partner,
                             int moving_is_store) {
  for (size_t i = from + 1; i < to; i++) {
    const MirInst *in = &fn->insns[i];
    if (i == partner) {
      continue;
    }
    if (moving_is_store && in->a.kind == MIR_OPK_MEM &&
        !mir_slp_mem_disjoint(fn, def_count, def_at, &in->a, base, disp, 0)) {
      return 0;
    }
    if (in->dst.kind == MIR_OPK_MEM &&
        !mir_slp_mem_disjoint(fn, def_count, def_at, &in->dst, base, disp,
                              0)) {
      return 0;
    }
  }
  return 1;
}

static void mir_slp_resolve_addr(const MirFunction *fn, const int *def_count,
                                 const size_t *def_at, MirVregId base,
                                 int disp, MirVregId *root_out,
                                 int *disp_out) {
  for (int depth = 0; depth < 6; depth++) {
    if (base == MIR_VREG_NONE || (size_t)base >= fn->vreg_count ||
        def_count[base] != 1) {
      break;
    }
    const MirInst *d = &fn->insns[def_at[base]];
    if (d->op == MIR_ADD && d->width == 8 && !d->is_float &&
        d->a.kind == MIR_OPK_VREG && d->b.kind == MIR_OPK_IMM) {
      disp += (int)d->b.imm;
      base = d->a.vreg;
      continue;
    }
    if (d->op == MIR_MOV && !d->is_float && d->width == 8 &&
        d->a.kind == MIR_OPK_VREG) {
      base = d->a.vreg;
      continue;
    }
    break;
  }
  *root_out = base;
  *disp_out = disp;
}

static int mir_slp_find_node(const MirSlpGraph *g, MirVregId lo, MirVregId hi) {
  for (int i = 0; i < g->node_count; i++) {
    if (g->nodes[i].kind != 3 && g->nodes[i].lo == lo && g->nodes[i].hi == hi) {
      return i;
    }
  }
  return -1;
}

static int mir_slp_pair_value(MirSlpGraph *g, MirVregId lo, MirVregId hi) {
  MirFunction *fn = g->fn;
  int found = mir_slp_find_node(g, lo, hi);
  if (found >= 0) {
    return found;
  }
  if (g->node_count >= MIR_SLP_MAX_NODES) {
    return -1;
  }

  if (lo == hi) {
    if (g->def_count[lo] > 1) {
      return -1;
    }
    int n = g->node_count++;
    g->nodes[n].lo = lo;
    g->nodes[n].hi = hi;
    g->nodes[n].lo_at = g->def_count[lo] == 1 ? g->def_at[lo] : 0;
    g->nodes[n].hi_at = g->nodes[n].lo_at;
    g->nodes[n].pair = MIR_VREG_NONE;
    g->nodes[n].kind = 2;
    g->nodes[n].child_a = -1;
    g->nodes[n].child_b = -1;
    g->nodes[n].keep_originals = 1;
    return n;
  }

  if (g->def_count[lo] != 1 || g->def_count[hi] != 1) {
    return -1;
  }
  size_t la = g->def_at[lo];
  size_t ha = g->def_at[hi];
  if (la < g->region_lo || ha < g->region_lo || la > g->region_hi ||
      ha > g->region_hi || la == ha) {
    return -1;
  }
  const MirInst *li = &fn->insns[la];
  const MirInst *hi_in = &fn->insns[ha];

  MirVregId lo_root = MIR_VREG_NONE, hi_root = MIR_VREG_NONE;
  int lo_disp = 0, hi_disp = 0;
  if (mir_slp_is_f64_load(li) && mir_slp_is_f64_load(hi_in)) {
    mir_slp_resolve_addr(fn, g->def_count, g->def_at, li->a.mem.base,
                         li->a.mem.disp, &lo_root, &lo_disp);
    mir_slp_resolve_addr(fn, g->def_count, g->def_at, hi_in->a.mem.base,
                         hi_in->a.mem.disp, &hi_root, &hi_disp);
  }
  if (mir_slp_is_f64_load(li) && mir_slp_is_f64_load(hi_in) &&
      hi_disp == lo_disp + 8 &&
      mir_slp_same_base(fn, g->def_count, g->def_at, lo_root, hi_root, 0)) {
    size_t early = la < ha ? la : ha;
    size_t late = la < ha ? ha : la;
    const MirInst *late_in = &fn->insns[late];
    if (!mir_slp_can_cross(fn, g->def_count, g->def_at, early, late,
                           late_in->a.mem.base, late_in->a.mem.disp, early,
                           0)) {
      return -1;
    }
    int n = g->node_count++;
    g->nodes[n].lo = lo;
    g->nodes[n].hi = hi;
    g->nodes[n].lo_at = la;
    g->nodes[n].hi_at = ha;
    g->nodes[n].pair = MIR_VREG_NONE;
    g->nodes[n].kind = 0;
    g->nodes[n].child_a = -1;
    g->nodes[n].child_b = -1;
    g->nodes[n].keep_originals = 0;
    return n;
  }

  if (mir_slp_is_f64_binop(li) && mir_slp_is_f64_binop(hi_in) &&
      li->op == hi_in->op && la < ha) {
    int ca = mir_slp_pair_value(g, li->a.vreg, hi_in->a.vreg);
    if (ca < 0) {
      return -1;
    }
    int cb = mir_slp_pair_value(g, li->b.vreg, hi_in->b.vreg);
    if (cb < 0) {
      return -1;
    }
    int n = g->node_count++;
    g->nodes[n].lo = lo;
    g->nodes[n].hi = hi;
    g->nodes[n].lo_at = la;
    g->nodes[n].hi_at = ha;
    g->nodes[n].pair = MIR_VREG_NONE;
    g->nodes[n].kind = 1;
    g->nodes[n].op = li->op;
    g->nodes[n].child_a = ca;
    g->nodes[n].child_b = cb;
    g->nodes[n].keep_originals = 0;
    return n;
  }

  return -1;
}

static void mir_slp_mark_escapes(MirSlpGraph *g, size_t st_lo, size_t st_hi) {
  MirFunction *fn = g->fn;
  for (int n = 0; n < g->node_count; n++) {
    MirSlpNode *node = &g->nodes[n];
    if (node->kind == 2 || node->kind == 3 || node->keep_originals) {
      continue;
    }
    int internal_lo = 0;
    int internal_hi = 0;
    if (fn->insns[st_lo].a.kind == MIR_OPK_VREG &&
        fn->insns[st_lo].a.vreg == node->lo) {
      internal_lo++;
    }
    if (fn->insns[st_hi].a.kind == MIR_OPK_VREG &&
        fn->insns[st_hi].a.vreg == node->hi) {
      internal_hi++;
    }
    for (int m = 0; m < g->node_count; m++) {
      if (m == n || g->nodes[m].keep_originals) {
        continue;
      }
      const MirInst *ml = &fn->insns[g->nodes[m].lo_at];
      const MirInst *mh = &fn->insns[g->nodes[m].hi_at];
      const MirInst *pair[2] = {ml, mh};
      for (int k = 0; k < 2; k++) {
        const MirInst *in = pair[k];
        if (in->a.kind == MIR_OPK_VREG && in->a.vreg == node->lo) {
          internal_lo++;
        }
        if (in->b.kind == MIR_OPK_VREG && in->b.vreg == node->lo) {
          internal_lo++;
        }
        if (in->a.kind == MIR_OPK_VREG && in->a.vreg == node->hi) {
          internal_hi++;
        }
        if (in->b.kind == MIR_OPK_VREG && in->b.vreg == node->hi) {
          internal_hi++;
        }
      }
    }
    if (g->use_count[node->lo] != internal_lo ||
        g->use_count[node->hi] != internal_hi) {
      node->keep_originals = 1;
    }
  }
  int changed = 1;
  while (changed) {
    changed = 0;
    for (int n = 0; n < g->node_count; n++) {
      const MirSlpNode *node = &g->nodes[n];
      if (!node->keep_originals || node->kind != 1) {
        continue;
      }
      int kids[2] = {node->child_a, node->child_b};
      for (int k = 0; k < 2; k++) {
        if (kids[k] >= 0 && !g->nodes[kids[k]].keep_originals &&
            g->nodes[kids[k]].kind != 2) {
          g->nodes[kids[k]].keep_originals = 1;
          changed = 1;
        }
      }
    }
  }
}

typedef struct {
  size_t at;
  MirInst inst;
} MirSlpEmit;

static int mir_slp_emit_node(MirSlpGraph *g, int n, size_t consumer_anchor,
                             MirSlpEmit *out, int *out_count,
                             size_t *anchor_out) {
  MirFunction *fn = g->fn;
  MirSlpNode *node = &g->nodes[n];
  size_t anchor;
  if (node->pair != MIR_VREG_NONE) {
    if (anchor_out) {
      *anchor_out = node->lo_at;
    }
    return 1;
  }
  switch (node->kind) {
  case 0:
    anchor = node->lo_at < node->hi_at ? node->lo_at : node->hi_at;
    break;
  case 1:
    anchor = node->lo_at > node->hi_at ? node->lo_at : node->hi_at;
    break;
  default:
    anchor = consumer_anchor;
    if (g->def_count[node->lo] == 1 && g->def_at[node->lo] >= anchor) {
      return 0;
    }
    break;
  }
  if (node->child_a >= 0 &&
      !mir_slp_emit_node(g, node->child_a, anchor, out, out_count, NULL)) {
    return 0;
  }
  if (node->child_b >= 0 &&
      !mir_slp_emit_node(g, node->child_b, anchor, out, out_count, NULL)) {
    return 0;
  }
  node->pair = mir_new_vreg(fn, MIR_RC_XMM, 16);
  if (node->pair == MIR_VREG_NONE) {
    return 0;
  }
  MirSlpEmit *slot = &out[(*out_count)++];
  MirInst *in = &slot->inst;
  slot->at = anchor;
  memset(in, 0, sizeof(*in));
  in->is_float = 1;
  in->width = 16;
  in->ir_index = -1;
  switch (node->kind) {
  case 0: {
    const MirInst *l0 = &fn->insns[node->lo_at];
    in->op = MIR_MOV;
    in->dst = mir_op_vreg(node->pair);
    in->a = l0->a;
    break;
  }
  case 1:
    in->op = node->op;
    in->dst = mir_op_vreg(node->pair);
    in->a = mir_op_vreg(g->nodes[node->child_a].pair);
    in->b = mir_op_vreg(g->nodes[node->child_b].pair);
    break;
  case 2:
    in->op = MIR_FDUP;
    in->dst = mir_op_vreg(node->pair);
    in->a = mir_op_vreg(node->lo);
    break;
  default:
    return 0;
  }
  if (anchor_out) {
    *anchor_out = anchor;
  }
  return 1;
}

static int mir_slp_try_store_pair(MirFunction *fn, const int *def_count,
                                  const size_t *def_at, const int *use_count,
                                  size_t s_lo, size_t s_hi, int *changed) {
  MirSlpGraph g = {0};
  g.fn = fn;
  g.def_count = def_count;
  g.def_at = def_at;
  g.use_count = use_count;

  const MirInst *st_lo = &fn->insns[s_lo];
  const MirInst *st_hi = &fn->insns[s_hi];

  int root = -1;
  {
    size_t lo = s_lo;
    while (lo > 0 && mir_slp_region_ok(fn, lo - 1, lo - 1)) {
      lo--;
    }
    g.region_lo = lo;
    g.region_hi = s_hi;
    if (!mir_slp_region_ok(fn, s_lo, s_hi)) {
      return 0;
    }
    root = mir_slp_pair_value(&g, st_lo->a.vreg, st_hi->a.vreg);
  }
  if (root < 0) {
    return 0;
  }
  if (!mir_slp_can_cross(fn, def_count, def_at, s_lo, s_hi,
                         st_lo->dst.mem.base, st_lo->dst.mem.disp, s_hi, 1)) {
    return 0;
  }
  if (g.nodes[root].kind == 2) {
    return 0;
  }

  mir_slp_mark_escapes(&g, s_lo, s_hi);

  MirSlpEmit emitted[MIR_SLP_MAX_NODES + 2];
  int emitted_count = 0;
  size_t root_anchor = 0;
  if (!mir_slp_emit_node(&g, root, s_hi, emitted, &emitted_count,
                         &root_anchor)) {
    return 0;
  }
  if (root_anchor >= s_hi) {
    return 0;
  }
  {
    MirSlpEmit *slot = &emitted[emitted_count++];
    MirInst *st = &slot->inst;
    slot->at = s_hi;
    memset(st, 0, sizeof(*st));
    st->op = MIR_MOV;
    st->is_float = 1;
    st->width = 16;
    st->ir_index = -1;
    st->dst = st_lo->dst;
    st->a = mir_op_vreg(g.nodes[root].pair);
  }

  unsigned char *drop = calloc(fn->insn_count, 1);
  if (!drop) {
    return 0;
  }
  drop[s_lo] = 1;
  drop[s_hi] = 1;
  for (int n = 0; n < g.node_count; n++) {
    if (!g.nodes[n].keep_originals && g.nodes[n].kind != 2) {
      drop[g.nodes[n].lo_at] = 1;
      drop[g.nodes[n].hi_at] = 1;
    }
  }

  size_t new_cap = fn->insn_count + (size_t)emitted_count;
  MirInst *rebuilt = malloc(new_cap * sizeof(MirInst));
  if (!rebuilt) {
    free(drop);
    return 0;
  }
  size_t w = 0;
  for (size_t i = 0; i < fn->insn_count; i++) {
    for (int e = 0; e < emitted_count; e++) {
      if (emitted[e].at == i) {
        rebuilt[w++] = emitted[e].inst;
      }
    }
    if (drop[i]) {
      continue;
    }
    rebuilt[w++] = fn->insns[i];
  }
  free(fn->insns);
  fn->insns = rebuilt;
  fn->insn_count = w;
  fn->insn_capacity = new_cap;
  free(drop);
  if (changed) {
    *changed = 1;
  }
  return 1;
}

static void mir_slp_pair_f64(MirFunction *fn) {
  if (!fn || fn->insn_count < 4) {
    return;
  }
  for (int round = 0; round < 8; round++) {
    size_t n_vregs = fn->vreg_count;
    int *def_count = calloc(n_vregs, sizeof(int));
    size_t *def_at = calloc(n_vregs, sizeof(size_t));
    int *use_count = calloc(n_vregs, sizeof(int));
    if (!def_count || !def_at || !use_count) {
      free(def_count);
      free(def_at);
      free(use_count);
      return;
    }
    for (size_t i = 0; i < fn->insn_count; i++) {
      const MirInst *in = &fn->insns[i];
      if (in->dst.kind == MIR_OPK_VREG) {
        if (def_count[in->dst.vreg]++ == 0) {
          def_at[in->dst.vreg] = i;
        }
      }
      const MirOperand *reads[3] = {&in->a, &in->b,
                                    in->dst.kind == MIR_OPK_MEM ? &in->dst
                                                                : NULL};
      for (int k = 0; k < 3; k++) {
        const MirOperand *op = reads[k];
        if (!op) {
          continue;
        }
        if (op->kind == MIR_OPK_VREG) {
          use_count[op->vreg]++;
        } else if (op->kind == MIR_OPK_MEM) {
          if (op->mem.base != MIR_VREG_NONE) {
            use_count[op->mem.base]++;
          }
          if (op->mem.index != MIR_VREG_NONE) {
            use_count[op->mem.index]++;
          }
        }
      }
    }

    int changed = 0;
    static MettleEnvOnce slp_trace;
    int dbg = mettle_env_once(&slp_trace, "METTLE_SLP_TRACE") != NULL;
    for (size_t i = 0; i + 1 < fn->insn_count && !changed; i++) {
      const MirInst *a = &fn->insns[i];
      if (!mir_slp_is_f64_store(a)) {
        continue;
      }
      for (size_t j = i + 1; j < fn->insn_count && j < i + 24; j++) {
        const MirInst *b = &fn->insns[j];
        if (b->op == MIR_LABEL || b->op == MIR_JMP || b->op == MIR_JCC ||
            b->op == MIR_CMPBR || b->op == MIR_FCMPBR || b->op == MIR_CALL ||
            b->op == MIR_CALL_INDIRECT || b->op == MIR_RET) {
          break;
        }
        MirVregId ar = MIR_VREG_NONE, br = MIR_VREG_NONE;
        int adp = 0, bdp = 0;
        if (mir_slp_is_f64_store(b)) {
          mir_slp_resolve_addr(fn, def_count, def_at, a->dst.mem.base,
                               a->dst.mem.disp, &ar, &adp);
          mir_slp_resolve_addr(fn, def_count, def_at, b->dst.mem.base,
                               b->dst.mem.disp, &br, &bdp);
        }
        if (mir_slp_is_f64_store(b) && bdp == adp + 8 &&
            mir_slp_same_base(fn, def_count, def_at, ar, br, 0)) {
          if (dbg) {
            fprintf(stderr, "[slp] pair candidate @%zu/@%zu disp %d/%d\n", i,
                    j, a->dst.mem.disp, b->dst.mem.disp);
          }
          if (mir_slp_try_store_pair(fn, def_count, def_at, use_count, i, j,
                                     &changed)) {
            if (dbg) {
              fprintf(stderr, "[slp] FUSED @%zu/@%zu\n", i, j);
            }
            break;
          }
        }
      }
    }

    free(def_count);
    free(def_at);
    free(use_count);
    if (!changed) {
      return;
    }
  }
}

static size_t mir_label_index(const MirFunction *fn, const char *name);

#define MIR_JUMP_TABLE_MIN_CASES 5
#define MIR_JUMP_TABLE_MAX_SPAN 512

static int mir_jt_case(const MirInst *in, MirVregId *key, long long *value) {
  if (in->op != MIR_CMPBR || in->is_float || in->cc != 0x84 || in->width != 8 ||
      in->a.kind != MIR_OPK_VREG || in->b.kind != MIR_OPK_IMM ||
      in->dst.kind != MIR_OPK_LABEL || !in->dst.sym) {
    return 0;
  }
  if (*key != MIR_VREG_NONE && in->a.vreg != *key) {
    return 0;
  }
  *key = in->a.vreg;
  *value = in->b.imm;
  return 1;
}

static char *mir_jt_own_name(MirFunction *fn, const char *name) {
  char *copy = mettle_strdup(name);
  if (!copy) {
    return NULL;
  }
  if (fn->owned_sym_count >= fn->owned_sym_capacity) {
    size_t nc = fn->owned_sym_capacity ? fn->owned_sym_capacity * 2 : 8;
    char **grown = (char **)realloc(fn->owned_syms, nc * sizeof(char *));
    if (!grown) {
      free(copy);
      return NULL;
    }
    fn->owned_syms = grown;
    fn->owned_sym_capacity = nc;
  }
  fn->owned_syms[fn->owned_sym_count++] = copy;
  return copy;
}

static int mir_jt_label_is_free(const MirFunction *fn, const char *sym) {
  for (size_t k = 0; k < fn->insn_count; k++) {
    const MirInst *in = &fn->insns[k];
    if ((in->op == MIR_JMP || in->op == MIR_JCC || in->op == MIR_CMPBR ||
         in->op == MIR_FCMPBR) &&
        in->dst.kind == MIR_OPK_LABEL && in->dst.sym &&
        strcmp(in->dst.sym, sym) == 0) {
      return 0;
    }
    if (in->op == MIR_JMP_TABLE && in->aux) {
      const MirJumpTable *table = (const MirJumpTable *)in->aux;
      for (size_t s = 0; s < table->count; s++) {
        if (table->labels[s] && strcmp(table->labels[s], sym) == 0) {
          return 0;
        }
      }
    }
  }
  return 1;
}

static int mir_jt_skippable(const MirFunction *fn, size_t j, MirVregId key) {
  const MirInst *in = &fn->insns[j];
  MirVregId peek = key;
  long long value = 0;
  if (in->op == MIR_NOP) {
    return 1;
  }
  if (in->op != MIR_LABEL || in->dst.kind != MIR_OPK_LABEL || !in->dst.sym ||
      j + 1 >= fn->insn_count || !mir_jt_case(&fn->insns[j + 1], &peek, &value)) {
    return 0;
  }
  return mir_jt_label_is_free(fn, in->dst.sym);
}

static size_t mir_jt_scan_run(MirFunction *fn, size_t i, MirVregId *key,
                              long long *lo, long long *hi, size_t *cases) {
  size_t j = i;
  long long value = 0;
  while (j < fn->insn_count) {
    if (mir_jt_case(&fn->insns[j], key, &value)) {
      if (value < *lo) {
        *lo = value;
      }
      if (value > *hi) {
        *hi = value;
      }
      (*cases)++;
      j++;
      continue;
    }
    if (mir_jt_skippable(fn, j, *key)) {
      j++;
      continue;
    }
    break;
  }
  return j;
}

static const char *mir_jt_fallthrough_label(const MirFunction *fn, size_t j) {
  if ((fn->insns[j].op == MIR_LABEL || fn->insns[j].op == MIR_JMP) &&
      fn->insns[j].dst.kind == MIR_OPK_LABEL) {
    return fn->insns[j].dst.sym;
  }
  return NULL;
}

static int mir_jt_fill_slots(MirFunction *fn, size_t i, size_t j, long long lo,
                             char **slots) {
  for (size_t k = i; k < j; k++) {
    if (fn->insns[k].op != MIR_CMPBR) {
      continue;
    }
    const long long slot = fn->insns[k].b.imm - lo;
    if (slots[slot]) {
      return 0;
    }
    slots[slot] = mir_jt_own_name(fn, fn->insns[k].dst.sym);
    if (!slots[slot]) {
      return 0;
    }
  }
  return 1;
}

static int mir_jt_targets_are_forward(MirFunction *fn, size_t i, size_t j) {
  for (size_t k = i; k < j; k++) {
    if (fn->insns[k].op != MIR_CMPBR) {
      continue;
    }
    const size_t at = mir_label_index(fn, fn->insns[k].dst.sym);
    if (at == (size_t)-1 || at <= j) {
      return 0;
    }
  }
  return 1;
}

static void mir_jt_emit_dispatch(MirFunction *fn, size_t i, size_t j,
                                 MirVregId key, MirVregId biased, long long lo,
                                 long long span, char *deflt,
                                 MirJumpTable *table) {
  MirInst bias = {0};
  bias.op = lo == 0 ? MIR_MOV : MIR_SUB;
  bias.dst = mir_op_vreg(biased);
  bias.a = mir_op_vreg(key);
  bias.b = lo == 0 ? mir_op_none() : mir_op_imm(lo);
  bias.width = 8;
  bias.ir_index = fn->insns[i].ir_index;

  MirInst guard = {0};
  guard.op = MIR_CMPBR;
  guard.dst = mir_op_label(deflt);
  guard.a = mir_op_vreg(biased);
  guard.b = mir_op_imm(span - 1);
  guard.width = 8;
  guard.is_unsigned = 1;
  guard.cc = 0x87;
  guard.ir_index = fn->insns[i].ir_index;

  MirInst dispatch = {0};
  dispatch.op = MIR_JMP_TABLE;
  dispatch.a = mir_op_vreg(biased);
  dispatch.width = 8;
  dispatch.aux = table;
  dispatch.ir_index = fn->insns[i].ir_index;

  fn->insns[i] = bias;
  fn->insns[i + 1] = guard;
  fn->insns[i + 2] = dispatch;
  for (size_t k = i + 3; k < j; k++) {
    MirInst nop = {0};
    nop.op = MIR_NOP;
    nop.ir_index = -1;
    fn->insns[k] = nop;
  }
}

static void mir_build_jump_tables(MirFunction *fn) {
  size_t tables = 0;
  if (!fn || fn->insn_count == 0) {
    return;
  }
  for (size_t i = 0; i + MIR_JUMP_TABLE_MIN_CASES < fn->insn_count &&
                     tables < MIR_MAX_JUMP_TABLES;
       i++) {
    MirVregId key = MIR_VREG_NONE;
    long long value = 0;
    if (!mir_jt_case(&fn->insns[i], &key, &value)) {
      continue;
    }
    size_t cases = 0;
    long long lo = value;
    long long hi = value;
    const size_t j = mir_jt_scan_run(fn, i, &key, &lo, &hi, &cases);
    const long long span = hi - lo + 1;
    if (cases < MIR_JUMP_TABLE_MIN_CASES || span > MIR_JUMP_TABLE_MAX_SPAN ||
        span > 2 * (long long)cases || j >= fn->insn_count) {
      i = j > i ? j - 1 : i;
      continue;
    }

    const char *fallthrough = mir_jt_fallthrough_label(fn, j);
    if (!fallthrough) {
      i = j - 1;
      continue;
    }

    char **slots = (char **)calloc((size_t)span, sizeof(char *));
    MirJumpTable *table = (MirJumpTable *)calloc(1, sizeof(MirJumpTable));
    if (!slots || !table) {
      free(slots);
      free(table);
      return;
    }
    const int filled = mir_jt_fill_slots(fn, i, j, lo, slots);
    char *deflt = filled ? mir_jt_own_name(fn, fallthrough) : NULL;
    const int forward = mir_jt_targets_are_forward(fn, i, j);
    const MirVregId biased = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (!filled || !deflt || !forward || biased == MIR_VREG_NONE) {
      free(slots);
      free(table);
      i = j - 1;
      continue;
    }
    for (long long k = 0; k < span; k++) {
      if (!slots[k]) {
        slots[k] = deflt;
      }
    }
    table->labels = slots;
    table->count = (size_t)span;
    if (!mir_function_own_aux(fn, table)) {
      free(slots);
      i = j - 1;
      continue;
    }
    if (!mir_function_own_aux(fn, slots)) {
      i = j - 1;
      continue;
    }

    mir_jt_emit_dispatch(fn, i, j, key, biased, lo, span, deflt, table);
    tables++;
    i = j - 1;
  }
}

#define MIR_ROTATE_MAX_BACK_EDGES 8
#define MIR_ROTATE_MAX_PREFIX 2
#define MIR_ROTATE_MAX_PREFIXED_LOOPS 64

static int mir_insert_at(MirFunction *fn, size_t at, const MirInst *inst) {
  if (fn->insn_count >= fn->insn_capacity) {
    size_t nc = fn->insn_capacity ? fn->insn_capacity * 2 : 32;
    MirInst *grown = (MirInst *)realloc(fn->insns, nc * sizeof(MirInst));
    if (!grown) {
      fn->has_error = 1;
      return 0;
    }
    fn->insns = grown;
    fn->insn_capacity = nc;
  }
  if (at > fn->insn_count) {
    at = fn->insn_count;
  }
  memmove(&fn->insns[at + 1], &fn->insns[at],
          (fn->insn_count - at) * sizeof(MirInst));
  fn->insns[at] = *inst;
  fn->insn_count++;
  return 1;
}

static size_t mir_label_index(const MirFunction *fn, const char *name);

static size_t mir_succ_count(const MirFunction *fn, size_t at) {
  const MirInst *in = &fn->insns[at];
  size_t fall = (at + 1 < fn->insn_count) ? 1u : 0u;
  if (in->op == MIR_RET) {
    return 0;
  }
  if (in->op == MIR_INLINE_ASM) {
    return (size_t)-1;
  }
  if (in->op == MIR_JMP_TABLE) {
    const MirJumpTable *tbl = (const MirJumpTable *)in->aux;
    return tbl ? tbl->count : (size_t)-1;
  }
  if (in->op == MIR_JMP) {
    return 1;
  }
  if (in->op == MIR_JCC || in->op == MIR_CMPBR) {
    return 1u + fall;
  }
  return fall;
}

typedef struct {
  size_t *start;
  size_t *edge;
  size_t *stack;
  unsigned char *body;
  size_t insns;
} MirRotateCfg;

typedef struct {
  const char *name;
  size_t *pos;
  size_t count;
  size_t capacity;
  int in_table;
  size_t def_plus_one;
} MirRotateRefList;

typedef struct {
  MirRotateRefList *lists;
  size_t mask;
  int stale;
} MirRotateRefs;

static size_t mir_rotate_label_def(const MirFunction *fn,
                                   const MirRotateRefs *refs,
                                   const char *name);

static size_t mir_rotate_succ_at(const MirFunction *fn,
                                 const MirRotateRefs *refs, size_t at,
                                 size_t k) {
  const MirInst *in = &fn->insns[at];
  const char *label = NULL;
  size_t found;
  if (in->op == MIR_JMP_TABLE) {
    const MirJumpTable *tbl = (const MirJumpTable *)in->aux;
    label = (tbl && k < tbl->count) ? tbl->labels[k] : NULL;
  } else if (in->op == MIR_JMP || in->op == MIR_JCC || in->op == MIR_CMPBR) {
    if (k != 0) {
      return at + 1;
    }
    label = (in->dst.kind == MIR_OPK_LABEL) ? in->dst.sym : NULL;
  } else {
    return at + 1;
  }
  if (!label) {
    return (size_t)-1;
  }
  found = mir_rotate_label_def(fn, refs, label);
  return found;
}

static void mir_rotate_cfg_destroy(MirRotateCfg *cfg) {
  free(cfg->start);
  free(cfg->edge);
  free(cfg->stack);
  free(cfg->body);
  memset(cfg, 0, sizeof(*cfg));
}

static int mir_rotate_cfg_build(const MirFunction *fn, MirRotateCfg *cfg,
                                const MirRotateRefs *refs) {
  size_t n = fn->insn_count;
  size_t total = 0;
  mir_rotate_cfg_destroy(cfg);
  cfg->start = (size_t *)calloc(n + 2u, sizeof(size_t));
  cfg->stack = (size_t *)malloc(n * sizeof(size_t));
  cfg->body = (unsigned char *)malloc(n);
  if (!cfg->start || !cfg->stack || !cfg->body) {
    mir_rotate_cfg_destroy(cfg);
    return 0;
  }
  for (size_t i = 0; i < n; i++) {
    size_t count = mir_succ_count(fn, i);
    if (count == (size_t)-1) {
      mir_rotate_cfg_destroy(cfg);
      return 0;
    }
    for (size_t s = 0; s < count; s++) {
      size_t t = mir_rotate_succ_at(fn, refs, i, s);
      if (t == (size_t)-1 || t >= n) {
        mir_rotate_cfg_destroy(cfg);
        return 0;
      }
      cfg->start[t + 2u]++;
    }
    total += count;
  }
  for (size_t i = 0; i < n; i++) {
    cfg->start[i + 2u] += cfg->start[i + 1u];
  }
  cfg->edge = (size_t *)malloc((total ? total : 1u) * sizeof(size_t));
  if (!cfg->edge) {
    mir_rotate_cfg_destroy(cfg);
    return 0;
  }
  for (size_t i = 0; i < n; i++) {
    size_t count = mir_succ_count(fn, i);
    for (size_t s = 0; s < count; s++) {
      cfg->edge[cfg->start[mir_rotate_succ_at(fn, refs, i, s) + 1u]++] = i;
    }
  }
  cfg->insns = n;
  return 1;
}

static int mir_loop_body_marks(const MirRotateCfg *cfg, size_t header,
                               const size_t *bes, size_t nbe) {
  size_t top = 0;
  memset(cfg->body, 0, cfg->insns);
  for (size_t e = 0; e < nbe; e++) {
    if (!cfg->body[bes[e]]) {
      cfg->body[bes[e]] = 1;
      cfg->stack[top++] = bes[e];
    }
  }
  while (top > 0) {
    size_t at = cfg->stack[--top];
    for (size_t p = cfg->start[at]; p < cfg->start[at + 1u]; p++) {
      size_t pred = cfg->edge[p];
      if (pred == header || cfg->body[pred]) {
        continue;
      }
      cfg->body[pred] = 1;
      cfg->stack[top++] = pred;
    }
  }
  return 1;
}

static void mir_rotate_refs_destroy(MirRotateRefs *refs) {
  if (refs->lists) {
    for (size_t s = 0; s <= refs->mask; s++) {
      free(refs->lists[s].pos);
    }
  }
  free(refs->lists);
  memset(refs, 0, sizeof(*refs));
}

static MirRotateRefList *mir_rotate_refs_find(const MirRotateRefs *refs,
                                              const char *name) {
  size_t h = mettle_fnv1a_hash(name) & refs->mask;
  while (refs->lists[h].name) {
    if (strcmp(refs->lists[h].name, name) == 0) {
      return &refs->lists[h];
    }
    h = (h + 1u) & refs->mask;
  }
  return NULL;
}

static MirRotateRefList *mir_rotate_refs_claim(MirRotateRefs *refs,
                                               const char *name) {
  size_t h = mettle_fnv1a_hash(name) & refs->mask;
  while (refs->lists[h].name) {
    if (strcmp(refs->lists[h].name, name) == 0) {
      return &refs->lists[h];
    }
    h = (h + 1u) & refs->mask;
  }
  refs->lists[h].name = name;
  return &refs->lists[h];
}

static int mir_rotate_ref_push(MirRotateRefList *list, size_t at) {
  if (list->count >= list->capacity) {
    size_t capacity = list->capacity ? list->capacity * 2u : 4u;
    size_t *grown = (size_t *)realloc(list->pos, capacity * sizeof(size_t));
    if (!grown) {
      return 0;
    }
    list->pos = grown;
    list->capacity = capacity;
  }
  list->pos[list->count++] = at;
  return 1;
}

static int mir_rotate_refs_build(const MirFunction *fn, MirRotateRefs *refs) {
  size_t names = 0;
  size_t cap = 16;
  mir_rotate_refs_destroy(refs);
  for (size_t i = 0; i < fn->insn_count; i++) {
    const MirInst *in = &fn->insns[i];
    if (in->dst.kind == MIR_OPK_LABEL && in->dst.sym) {
      names++;
    }
    if (in->op == MIR_JMP_TABLE && in->aux) {
      names += ((const MirJumpTable *)in->aux)->count;
    }
  }
  while (cap < names * 2u) {
    cap *= 2u;
  }
  refs->lists = (MirRotateRefList *)calloc(cap, sizeof(MirRotateRefList));
  if (!refs->lists) {
    return 0;
  }
  refs->mask = cap - 1u;
  for (size_t i = 0; i < fn->insn_count; i++) {
    const MirInst *in = &fn->insns[i];
    if (in->dst.kind == MIR_OPK_LABEL && in->dst.sym &&
        !mir_rotate_ref_push(mir_rotate_refs_claim(refs, in->dst.sym), i)) {
      mir_rotate_refs_destroy(refs);
      return 0;
    }
  }
  for (size_t i = 0; i < fn->insn_count; i++) {
    const MirJumpTable *tbl;
    if (fn->insns[i].op != MIR_JMP_TABLE || !fn->insns[i].aux) {
      continue;
    }
    tbl = (const MirJumpTable *)fn->insns[i].aux;
    for (size_t e = 0; e < tbl->count; e++) {
      if (tbl->labels[e]) {
        mir_rotate_refs_claim(refs, tbl->labels[e])->in_table = 1;
      }
    }
  }
  refs->stale = 0;
  return 1;
}

static int mir_rotate_ref_move(MirRotateRefList *list, size_t from,
                               size_t to) {
  for (size_t k = 0; list && k < list->count; k++) {
    if (list->pos[k] == from) {
      list->pos[k] = to;
      return 1;
    }
  }
  return 0;
}

static void mir_rotate_refs_swapped(MirRotateRefs *refs, size_t j,
                                    const char *hname, const char *ename) {
  MirRotateRefList *head = mir_rotate_refs_find(refs, hname);
  MirRotateRefList *leave = mir_rotate_refs_find(refs, ename);
  if (head == leave) {
    refs->stale |= head == NULL;
    return;
  }
  if (!mir_rotate_ref_move(head, j, j + 1u) ||
      !mir_rotate_ref_move(leave, j + 1u, j)) {
    refs->stale = 1;
  }
}

static void mir_rotate_refs_inserted(MirRotateRefs *refs, size_t q,
                                     const char *name) {
  MirRotateRefList *list;
  size_t k;
  for (size_t s = 0; s <= refs->mask; s++) {
    for (size_t p = 0; p < refs->lists[s].count; p++) {
      if (refs->lists[s].pos[p] >= q) {
        refs->lists[s].pos[p]++;
      }
    }
  }
  list = mir_rotate_refs_find(refs, name);
  if (!list || !mir_rotate_ref_push(list, q)) {
    refs->stale = 1;
    return;
  }
  k = list->count - 1u;
  while (k > 0 && list->pos[k - 1u] > q) {
    list->pos[k] = list->pos[k - 1u];
    k--;
  }
  list->pos[k] = q;
}

static int mir_rotate_note_back_edge(const MirFunction *fn, size_t j,
                                     size_t k, size_t *bes, size_t *nbe) {
  if (fn->insns[k].op != MIR_JMP || k <= j + 1) {
    return 0;
  }
  if (*nbe >= MIR_ROTATE_MAX_BACK_EDGES) {
    return 0;
  }
  bes[(*nbe)++] = k;
  return 1;
}

static int mir_rotate_back_edges(const MirFunction *fn,
                                 const MirRotateRefs *refs, size_t j,
                                 const char *hname, size_t *bes,
                                 size_t *out_count) {
  size_t nbe = 0;
  const MirRotateRefList *list = mir_rotate_refs_find(refs, hname);

  if (!list) {
    return 0;
  }
  for (size_t p = 0; p < list->count; p++) {
    size_t k = list->pos[p];
    if (k != j && !mir_rotate_note_back_edge(fn, j, k, bes, &nbe)) {
      return 0;
    }
  }
  if (nbe == 0 || list->in_table) {
    return 0;
  }
  *out_count = nbe;
  return 1;
}

static size_t mir_rotate_label_def(const MirFunction *fn,
                                   const MirRotateRefs *refs,
                                   const char *name) {
  MirRotateRefList *list = mir_rotate_refs_find(refs, name);
  if (!list) {
    return (size_t)-1;
  }
  if (list->def_plus_one > 0) {
    size_t at = list->def_plus_one - 1u;
    if (at < fn->insn_count && mir_insn_defines_label(&fn->insns[at], name)) {
      return at;
    }
  }
  for (size_t k = 0; k < list->count; k++) {
    if (mir_insn_defines_label(&fn->insns[list->pos[k]], name)) {
      list->def_plus_one = list->pos[k] + 1u;
      return list->pos[k];
    }
  }
  return (size_t)-1;
}

static int mir_rotate_test_leaves_loop(MirFunction *fn, MirRotateCfg *cfg,
                                       const MirRotateRefs *refs, size_t j,
                                       const char *ename, const size_t *bes,
                                       size_t nbe, int *fatal) {
  size_t elabel = mir_rotate_label_def(fn, refs, ename);

  *fatal = 0;
  if (elabel == (size_t)-1 || elabel == j) {
    return 0;
  }
  if (cfg->insns != fn->insn_count && !mir_rotate_cfg_build(fn, cfg, refs)) {
    *fatal = 1;
    return 0;
  }
  return mir_loop_body_marks(cfg, j, bes, nbe) && !cfg->body[elabel];
}

static int mir_rotate_back_edge_takes_test(MirFunction *fn,
                                           MirRotateRefs *refs, size_t be,
                                           const MirInst *test,
                                           const char *ename) {
  int need_exit_jump = be + 1 >= fn->insn_count ||
                       !mir_insn_defines_label(&fn->insns[be + 1], ename);
  int ir_index = fn->insns[be].ir_index;
  MirInst leave;

  fn->insns[be].op = MIR_CMPBR;
  fn->insns[be].a = test->a;
  fn->insns[be].b = test->b;
  fn->insns[be].width = test->width;
  fn->insns[be].is_unsigned = test->is_unsigned;
  fn->insns[be].cc = (unsigned char)(test->cc ^ 1u);
  if (!need_exit_jump) {
    return 1;
  }
  memset(&leave, 0, sizeof(leave));
  leave.op = MIR_JMP;
  leave.dst = mir_op_label(ename);
  leave.width = 8;
  leave.ir_index = ir_index;
  if (!mir_insert_at(fn, be + 1, &leave)) {
    return 0;
  }
  mir_rotate_refs_inserted(refs, be + 1, ename);
  return 1;
}

static int mir_rotate_apply(MirFunction *fn, MirRotateRefs *refs, size_t j,
                            const char *hname, const char *ename,
                            const size_t *bes, size_t nbe) {
  MirInst test = fn->insns[j + 1];
  MirInst tmp = fn->insns[j];

  fn->insns[j] = fn->insns[j + 1];
  fn->insns[j + 1] = tmp;
  mir_rotate_refs_swapped(refs, j, hname, ename);
  for (size_t e = nbe; e-- > 0;) {
    if (!mir_rotate_back_edge_takes_test(fn, refs, bes[e], &test, ename)) {
      return 0;
    }
  }
  return 1;
}

static int mir_rotate_prefix_insn_clones(const MirFunction *fn,
                                         const MirInst *in) {
  if (in->op != MIR_MOV && in->op != MIR_MOVZX && in->op != MIR_MOVSX) {
    return 0;
  }
  return in->dst.kind == MIR_OPK_VREG &&
         !fn->vregs[in->dst.vreg].address_taken &&
         (in->a.kind == MIR_OPK_VREG || in->a.kind == MIR_OPK_IMM ||
          (in->a.kind == MIR_OPK_MEM && !in->a.mem.phys_base_valid));
}

static int mir_rotate_header_at(const MirFunction *fn, size_t j,
                                size_t *prefix) {
  size_t n = 0;

  if (fn->insns[j].op != MIR_LABEL || fn->insns[j].dst.kind != MIR_OPK_LABEL ||
      !fn->insns[j].dst.sym) {
    return 0;
  }
  while (n < MIR_ROTATE_MAX_PREFIX && j + 1 + n < fn->insn_count &&
         mir_rotate_prefix_insn_clones(fn, &fn->insns[j + 1 + n])) {
    n++;
  }
  if (j + 1 + n >= fn->insn_count || fn->insns[j + 1 + n].op != MIR_CMPBR ||
      fn->insns[j + 1 + n].dst.kind != MIR_OPK_LABEL ||
      !fn->insns[j + 1 + n].dst.sym) {
    return 0;
  }
  *prefix = n;
  return 1;
}

static int mir_rotate_apply_prefixed(MirFunction *fn, MirRotateRefs *refs,
                                     size_t j, size_t n, const char *ename,
                                     const size_t *bes, size_t nbe) {
  MirInst label = fn->insns[j];
  MirInst test = fn->insns[j + 1 + n];
  MirInst clones[MIR_ROTATE_MAX_PREFIX];

  memcpy(clones, &fn->insns[j + 1], n * sizeof(MirInst));
  memmove(&fn->insns[j], &fn->insns[j + 1], (n + 1) * sizeof(MirInst));
  fn->insns[j + 1 + n] = label;
  for (size_t e = nbe; e-- > 0;) {
    if (!mir_rotate_back_edge_takes_test(fn, refs, bes[e], &test, ename)) {
      return 0;
    }
    for (size_t k = 0; k < n; k++) {
      if (!mir_insert_at(fn, bes[e] + k, &clones[k])) {
        return 0;
      }
    }
  }
  refs->stale = 1;
  return 1;
}

static void mir_rotate_loops(MirFunction *fn) {
  MirRotateCfg cfg = {0};
  MirRotateRefs refs = {0};
  size_t prefixed_left = MIR_ROTATE_MAX_PREFIXED_LOOPS;

  if (!fn || fn->insn_count < 3) {
    return;
  }
  if (!mir_rotate_refs_build(fn, &refs)) {
    return;
  }
  if (!mir_rotate_cfg_build(fn, &cfg, &refs)) {
    mir_rotate_refs_destroy(&refs);
    return;
  }
  for (size_t j = 0; j + 1 < fn->insn_count; j++) {
    size_t bes[MIR_ROTATE_MAX_BACK_EDGES];
    size_t nbe = 0;
    size_t prefix = 0;
    const char *hname;
    const char *ename;
    int fatal = 0;

    if (!mir_rotate_header_at(fn, j, &prefix)) {
      continue;
    }
    if (prefix > 0 && prefixed_left == 0) {
      continue;
    }
    hname = fn->insns[j].dst.sym;
    ename = fn->insns[j + 1 + prefix].dst.sym;
    if (refs.stale && !mir_rotate_refs_build(fn, &refs)) {
      mir_rotate_refs_destroy(&refs);
      mir_rotate_cfg_destroy(&cfg);
      return;
    }
    if (!mir_rotate_back_edges(fn, &refs, j, hname, bes, &nbe)) {
      continue;
    }
    if (!mir_rotate_test_leaves_loop(fn, &cfg, &refs, j, ename, bes, nbe,
                                     &fatal)) {
      if (fatal) {
        mir_rotate_refs_destroy(&refs);
        mir_rotate_cfg_destroy(&cfg);
        return;
      }
      continue;
    }
    if (prefix > 0) {
      prefixed_left--;
    }
    if (prefix > 0
            ? !mir_rotate_apply_prefixed(fn, &refs, j, prefix, ename, bes, nbe)
            : !mir_rotate_apply(fn, &refs, j, hname, ename, bes, nbe)) {
      mir_rotate_refs_destroy(&refs);
      mir_rotate_cfg_destroy(&cfg);
      return;
    }
  }
  mir_rotate_refs_destroy(&refs);
  mir_rotate_cfg_destroy(&cfg);
}

static size_t mir_label_index_scan(const MirFunction *fn, const char *name) {
  for (size_t i = 0; i < fn->insn_count; i++) {
    if (mir_insn_defines_label(&fn->insns[i], name)) {
      return i;
    }
  }
  return (size_t)-1;
}

static size_t mir_label_hash(const char *s) {
  size_t h = (size_t)1469598103934665603ULL;
  for (; *s; s++) {
    h ^= (size_t)(unsigned char)*s;
    h *= (size_t)1099511628211ULL;
  }
  return h;
}

static void mir_label_index_build(MirFunction *fn) {
  size_t labels = 0;
  for (size_t i = 0; i < fn->insn_count; i++) {
    const MirInst *in = &fn->insns[i];
    if (in->op == MIR_LABEL && in->dst.kind == MIR_OPK_LABEL && in->dst.sym) {
      labels++;
    }
  }
  size_t capacity = 16;
  while (capacity < labels * 2u) {
    capacity *= 2u;
  }
  size_t *slots = (size_t *)calloc(capacity, sizeof(size_t));
  if (!slots) {
    return;
  }
  size_t mask = capacity - 1u;
  for (size_t i = 0; i < fn->insn_count; i++) {
    const MirInst *in = &fn->insns[i];
    if (in->op != MIR_LABEL || in->dst.kind != MIR_OPK_LABEL || !in->dst.sym) {
      continue;
    }
    size_t h = mir_label_hash(in->dst.sym) & mask;
    int duplicate = 0;
    while (slots[h]) {
      if (mir_insn_defines_label(&fn->insns[slots[h] - 1u], in->dst.sym)) {
        duplicate = 1;
        break;
      }
      h = (h + 1u) & mask;
    }
    if (!duplicate) {
      slots[h] = i + 1u;
    }
  }
  free(fn->label_slots);
  fn->label_slots = slots;
  fn->label_slot_capacity = capacity;
  fn->label_slot_insns = fn->insn_count;
}

static size_t mir_label_index(const MirFunction *fn, const char *name) {
  if (!fn || !name) {
    return (size_t)-1;
  }
  MirFunction *mutable_fn = (MirFunction *)fn;
  if (!mutable_fn->label_slots ||
      mutable_fn->label_slot_insns != fn->insn_count) {
    mir_label_index_build(mutable_fn);
  }
  if (mutable_fn->label_slots) {
    size_t mask = mutable_fn->label_slot_capacity - 1u;
    size_t h = mir_label_hash(name) & mask;
    while (mutable_fn->label_slots[h]) {
      size_t candidate = mutable_fn->label_slots[h] - 1u;
      if (candidate < fn->insn_count &&
          mir_insn_defines_label(&fn->insns[candidate], name)) {
        return candidate;
      }
      h = (h + 1u) & mask;
    }
  }
  size_t found = mir_label_index_scan(fn, name);
  if (found != (size_t)-1) {
    mir_label_index_build(mutable_fn);
  }
  return found;
}

typedef struct {
  size_t target;
  size_t branch;
} MirBackEdge;

static size_t mir_collect_back_edges(const MirFunction *fn,
                                     MirBackEdge **out_edges) {
  *out_edges = NULL;
  size_t count = 0;
  for (int pass = 0; pass < 2; pass++) {
    size_t seen = 0;
    for (size_t k = 0; k < fn->insn_count; k++) {
      const MirInst *in = &fn->insns[k];
      if ((in->op != MIR_JMP && in->op != MIR_CMPBR && in->op != MIR_BT) ||
          in->dst.kind != MIR_OPK_LABEL || !in->dst.sym) {
        continue;
      }
      size_t t = mir_label_index(fn, in->dst.sym);
      if (t == (size_t)-1 || t > k) {
        continue;
      }
      if (pass == 1) {
        (*out_edges)[seen].target = t;
        (*out_edges)[seen].branch = k;
      }
      seen++;
    }
    if (pass == 0) {
      count = seen;
      if (count == 0) {
        return 0;
      }
      *out_edges = (MirBackEdge *)malloc(count * sizeof(MirBackEdge));
      if (!*out_edges) {
        return 0;
      }
    }
  }
  return count;
}

static int mir_enclosing_loop_from(const MirBackEdge *edges, size_t edge_count,
                                   size_t p, size_t *lo, size_t *hi) {
  int found = 0;
  for (size_t e = 0; e < edge_count; e++) {
    size_t t = edges[e].target;
    size_t k = edges[e].branch;
    if (k <= p || t > p) {
      continue;
    }
    if (!found || t > *lo) {
      *lo = t;
      *hi = k;
      found = 1;
    }
  }
  return found;
}

static int mir_operand_uses_vreg(const MirOperand *op, MirVregId v) {
  if (!op || v == MIR_VREG_NONE) {
    return 0;
  }
  if (op->kind == MIR_OPK_VREG) {
    return op->vreg == v;
  }
  if (op->kind == MIR_OPK_MEM) {
    return op->mem.base == v || op->mem.index == v;
  }
  return 0;
}

static int mir_inst_uses_vreg(const MirInst *in, MirVregId v) {
  if (!in) {
    return 0;
  }
  if (mir_operand_uses_vreg(&in->a, v) ||
      mir_operand_uses_vreg(&in->b, v)) {
    return 1;
  }
  return in->dst.kind == MIR_OPK_MEM && mir_operand_uses_vreg(&in->dst, v);
}

static size_t mir_first_use_index(const MirFunction *fn, MirVregId v,
                                  size_t def) {
  for (size_t i = 0; i < fn->insn_count; i++) {
    if (i == def) {
      continue;
    }
    if (mir_inst_uses_vreg(&fn->insns[i], v)) {
      return i;
    }
  }
  return (size_t)-1;
}

static size_t mir_last_use_index(const MirFunction *fn, MirVregId v,
                                 size_t def) {
  size_t last = (size_t)-1;
  for (size_t i = 0; i < fn->insn_count; i++) {
    if (i == def) {
      continue;
    }
    if (mir_inst_uses_vreg(&fn->insns[i], v)) {
      last = i;
    }
  }
  return last;
}

static size_t mir_const_def_index(const MirFunction *fn, MirVregId v,
                                  int is_float) {
  for (size_t i = 0; i < fn->insn_count; i++) {
    const MirInst *in = &fn->insns[i];
    if (in->op != MIR_MOV || in->is_float != is_float ||
        in->dst.kind != MIR_OPK_VREG || in->dst.vreg != v) {
      continue;
    }
    if (is_float) {
      if (in->a.kind == MIR_OPK_FIMM) {
        return i;
      }
    } else if (in->a.kind == MIR_OPK_IMM) {
      return i;
    }
  }
  return (size_t)-1;
}

static int mir_label_has_forward_target(const MirFunction *fn, const char *name,
                                        size_t label_index) {
  if (!name) {
    return 0;
  }
  for (size_t i = 0; i < label_index; i++) {
    const MirInst *in = &fn->insns[i];
    if (mir_op_has(in->op, MIR_OPF_LABEL_BRANCH) &&
        in->dst.kind == MIR_OPK_LABEL && in->dst.sym &&
        strcmp(in->dst.sym, name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int mir_all_uses_in_range(const MirFunction *fn, MirVregId v, size_t lo,
                                 size_t hi) {
  for (size_t i = 0; i < fn->insn_count; i++) {
    if (mir_inst_uses_vreg(&fn->insns[i], v) && (i < lo || i > hi)) {
      return 0;
    }
  }
  return 1;
}

static int mir_range_is_single_entry(const MirFunction *fn, size_t lo,
                                     size_t hi) {
  for (size_t i = 0; i < fn->insn_count; i++) {
    const MirInst *in = &fn->insns[i];
    size_t target;
    if (i >= lo && i <= hi) {
      continue;
    }
    if ((in->op != MIR_JMP && in->op != MIR_JCC && in->op != MIR_CMPBR &&
         in->op != MIR_BT && in->op != MIR_FCMPBR) ||
        in->dst.kind != MIR_OPK_LABEL || !in->dst.sym) {
      continue;
    }
    target = mir_label_index(fn, in->dst.sym);
    if (target != (size_t)-1 && target > lo && target <= hi) {
      return 0;
    }
  }
  return 1;
}

static int mir_insert_point_is_reached(const MirFunction *fn, size_t insert) {
  const MirInst *previous = NULL;

  if (insert == 0 || insert >= fn->insn_count) {
    return 1;
  }
  previous = &fn->insns[insert - 1];
  return previous->op != MIR_JMP && previous->op != MIR_RET;
}

static size_t mir_preheader_insert_index(const MirFunction *fn,
                                        size_t header) {
  if (header == 0) {
    return header;
  }
  if (fn->insns[header - 1].op == MIR_JMP) {
    return header - 1;
  }
  return header;
}

static size_t mir_const_insert_index(const MirFunction *fn, size_t first_use,
                                     size_t *loop_end) {
  size_t insert = first_use;
  *loop_end = first_use;
  for (size_t b = 0; b < fn->insn_count; b++) {
    const MirInst *br = &fn->insns[b];
    if ((br->op != MIR_JMP && br->op != MIR_JCC && br->op != MIR_CMPBR &&
         br->op != MIR_BT && br->op != MIR_FCMPBR) ||
        br->dst.kind != MIR_OPK_LABEL || !br->dst.sym) {
      continue;
    }
    size_t l = mir_label_index(fn, br->dst.sym);
    if (l == (size_t)-1 || l >= b || first_use < l || first_use > b) {
      continue;
    }
    if (mir_label_has_forward_target(fn, br->dst.sym, l)) {
      continue;
    }
    if (insert == first_use || l > insert) {
      insert = mir_preheader_insert_index(fn, l);
      *loop_end = b;
    }
  }
  return insert;
}

static size_t mir_loop_reg_pressure_uncached(const MirFunction *fn,
                                             size_t lo, size_t hi,
                                             MirRegClass rclass) {
  int *in_first = NULL;
  int *in_last = NULL;
  unsigned char *outside = NULL;
  int *delta = NULL;
  size_t best = 0;
  size_t span = 0;
  if (fn->vreg_count == 0 || fn->insn_count == 0 || hi < lo ||
      hi >= fn->insn_count) {
    return 0;
  }
  span = hi - lo + 2;
  in_first = (int *)malloc(fn->vreg_count * sizeof(int));
  in_last = (int *)malloc(fn->vreg_count * sizeof(int));
  outside = (unsigned char *)calloc(fn->vreg_count, 1);
  delta = (int *)calloc(span + 1, sizeof(int));
  if (!in_first || !in_last || !outside || !delta) {
    free(in_first);
    free(in_last);
    free(outside);
    free(delta);
    return (size_t)-1;
  }
  for (size_t v = 0; v < fn->vreg_count; v++) {
    in_first[v] = -1;
    in_last[v] = -1;
  }
  for (size_t i = 0; i < fn->insn_count; i++) {
    const MirInst *in = &fn->insns[i];
    const MirOperand *slots[3] = {&in->dst, &in->a, &in->b};
    for (int s = 0; s < 3; s++) {
      MirVregId ids[2];
      size_t n = 0;
      if (slots[s]->kind == MIR_OPK_VREG) {
        ids[n++] = slots[s]->vreg;
      } else if (slots[s]->kind == MIR_OPK_MEM) {
        ids[n++] = slots[s]->mem.base;
        ids[n++] = slots[s]->mem.index;
      }
      for (size_t k = 0; k < n; k++) {
        MirVregId v = ids[k];
        if (v == MIR_VREG_NONE || (size_t)v >= fn->vreg_count) {
          continue;
        }
        if (i < lo || i > hi) {
          outside[v] = 1;
          continue;
        }
        if (in_first[v] < 0) {
          in_first[v] = (int)i;
        }
        in_last[v] = (int)i;
      }
    }
  }
  for (size_t v = 0; v < fn->vreg_count; v++) {
    int from;
    int to;
    if (fn->vregs[v].rclass != rclass) {
      continue;
    }
    if (in_first[v] < 0) {
      continue;
    }
    from = outside[v] ? (int)lo : in_first[v];
    to = outside[v] ? (int)hi : in_last[v];
    delta[from - (int)lo]++;
    delta[to - (int)lo + 1]--;
  }
  {
    int live = 0;
    for (size_t i = 0; i + 1 < span; i++) {
      live += delta[i];
      if (live > 0 && (size_t)live > best) {
        best = (size_t)live;
      }
    }
  }
  free(in_first);
  free(in_last);
  free(outside);
  free(delta);
  return best;
}

static MTLC_THREAD_LOCAL size_t memo_generation;

static size_t mir_loop_reg_pressure(const MirFunction *fn, size_t lo,
                                    size_t hi, MirRegClass rclass) {
  static MTLC_THREAD_LOCAL size_t memo_seen;
  static MTLC_THREAD_LOCAL const MirFunction *memo_fn;
  static MTLC_THREAD_LOCAL size_t memo_lo;
  static MTLC_THREAD_LOCAL size_t memo_hi;
  static MTLC_THREAD_LOCAL MirRegClass memo_class;
  static MTLC_THREAD_LOCAL size_t memo_value;
  if (memo_seen == memo_generation && memo_fn == fn && memo_lo == lo &&
      memo_hi == hi && memo_class == rclass) {
    return memo_value;
  }
  memo_value = mir_loop_reg_pressure_uncached(fn, lo, hi, rclass);
  memo_seen = memo_generation;
  memo_fn = fn;
  memo_lo = lo;
  memo_hi = hi;
  memo_class = rclass;
  return memo_value;
}

static size_t mir_const_hoist_pressure_cap(MirRegClass rclass) {
  static MTLC_THREAD_LOCAL long gp = -2;
  static MTLC_THREAD_LOCAL long xmm = -2;

  if (gp == -2) {
    const char *spec = getenv("METTLE_CONST_HOIST_GP");
    gp = spec ? atol(spec) : 8;
  }
  if (xmm == -2) {
    const char *spec = getenv("METTLE_CONST_HOIST_XMM");
    xmm = spec ? atol(spec) : 8;
  }
  return (size_t)(rclass == MIR_RC_GP ? gp : xmm);
}

static void mir_place_const_pool(MirFunction *fn) {
  memo_generation++;
  if (!fn || (!fn->fconst_count && !fn->iconst_count) || fn->insn_count == 0) {
    return;
  }
  typedef struct {
    size_t def;
    size_t insert;
    MirInst inst;
  } ConstMove;
  size_t max_moves = fn->fconst_count + fn->iconst_count;
  ConstMove *moves = (ConstMove *)calloc(max_moves, sizeof(ConstMove));
  char *skip = (char *)calloc(fn->insn_count, 1);
  if (!moves || !skip) {
    free(moves);
    free(skip);
    return;
  }
  size_t nmove = 0;

  for (size_t i = 0; i < fn->iconst_count; i++) {
    MirVregId v = fn->iconsts[i].vreg;
    size_t def = mir_const_def_index(fn, v, 0);
    if (def == (size_t)-1) {
      continue;
    }
    size_t first = mir_first_use_index(fn, v, def);
    if (first == (size_t)-1) {
      continue;
    }
    size_t loop_end = first;
    size_t insert = mir_const_insert_index(fn, first, &loop_end);
    if (insert == first) {
      size_t last = mir_last_use_index(fn, v, def);
      if (last == (size_t)-1) {
        continue;
      }
      loop_end = last;
    }
    if ((insert > def && insert <= def + 1) || insert == def ||
        !mir_insert_point_is_reached(fn, insert) ||
        !mir_range_is_single_entry(fn, insert, loop_end) ||
        !mir_all_uses_in_range(fn, v, insert, loop_end)) {
      continue;
    }
    if (insert < def &&
        mir_loop_reg_pressure(fn, insert, loop_end, fn->vregs[v].rclass) >=
            mir_const_hoist_pressure_cap(fn->vregs[v].rclass)) {
      continue;
    }
    moves[nmove].def = def;
    moves[nmove].insert = insert;
    moves[nmove].inst = fn->insns[def];
    skip[def] = 1;
    nmove++;
  }
  for (size_t i = 0; i < fn->fconst_count; i++) {
    MirVregId v = fn->fconsts[i].vreg;
    size_t def = mir_const_def_index(fn, v, 1);
    if (def == (size_t)-1) {
      continue;
    }
    size_t first = mir_first_use_index(fn, v, def);
    if (first == (size_t)-1) {
      continue;
    }
    size_t loop_end = first;
    size_t insert = mir_const_insert_index(fn, first, &loop_end);
    if (insert == first) {
      size_t last = mir_last_use_index(fn, v, def);
      if (last == (size_t)-1) {
        continue;
      }
      loop_end = last;
    }
    if ((insert > def && insert <= def + 1) || insert == def ||
        !mir_insert_point_is_reached(fn, insert) ||
        !mir_range_is_single_entry(fn, insert, loop_end) ||
        !mir_all_uses_in_range(fn, v, insert, loop_end)) {
      continue;
    }
    if (insert < def &&
        mir_loop_reg_pressure(fn, insert, loop_end, fn->vregs[v].rclass) >=
            mir_const_hoist_pressure_cap(fn->vregs[v].rclass)) {
      continue;
    }
    moves[nmove].def = def;
    moves[nmove].insert = insert;
    moves[nmove].inst = fn->insns[def];
    skip[def] = 1;
    nmove++;
  }

  if (nmove == 0) {
    free(moves);
    free(skip);
    return;
  }

  MirInst *out = (MirInst *)malloc(fn->insn_count * sizeof(MirInst));
  if (!out) {
    free(moves);
    free(skip);
    return;
  }
  size_t w = 0;
  for (size_t i = 0; i <= fn->insn_count; i++) {
    for (size_t m = 0; m < nmove; m++) {
      if (moves[m].insert == i) {
        out[w++] = moves[m].inst;
      }
    }
    if (i == fn->insn_count) {
      break;
    }
    if (!skip[i]) {
      out[w++] = fn->insns[i];
    }
  }
  free(fn->insns);
  fn->insns = out;
  fn->insn_count = w;
  fn->insn_capacity = fn->insn_count;
  free(moves);
  free(skip);
}

static int mir_wide_imm_use(const MirInst *in) {
  if (in->is_float || in->width != 8 || in->b.kind != MIR_OPK_IMM ||
      (in->b.imm >= INT32_MIN && in->b.imm <= INT32_MAX)) {
    return 0;
  }
  switch (in->op) {
  case MIR_ADD:
  case MIR_SUB:
  case MIR_OR:
  case MIR_XOR:
  case MIR_IMUL:
  case MIR_CMP:
  case MIR_SETCC:
  case MIR_CMPBR:
    return 1;
  case MIR_AND:
  case MIR_TEST:
    return (unsigned long long)in->b.imm > 0xFFFFFFFFULL;
  default:
    return 0;
  }
}

typedef struct {
  size_t head;
  size_t end;
  size_t insert;
  size_t target;
  size_t uses;
  size_t first;
} MirWideLoop;

typedef struct {
  size_t *low;
  size_t *high;
  size_t *reach_low;
  size_t *reach_high;
  size_t *leader;
  size_t *calls;
  size_t *owner;
  size_t *open;
  size_t *at;
  long long *values;
  MirVregId *regs;
  MirInst *out;
  MirWideLoop *loops;
} MirWideScratch;

static void mir_wide_scratch_free(MirWideScratch *s) {
  free(s->low);
  free(s->high);
  free(s->reach_low);
  free(s->reach_high);
  free(s->leader);
  free(s->calls);
  free(s->owner);
  free(s->open);
  free(s->at);
  free(s->values);
  free(s->regs);
  free(s->out);
  free(s->loops);
}

static int mir_wide_scratch_init(MirWideScratch *s, size_t n, size_t uses) {
  s->low = (size_t *)malloc(n * sizeof(size_t));
  s->high = (size_t *)malloc(n * sizeof(size_t));
  s->reach_low = (size_t *)malloc(n * sizeof(size_t));
  s->reach_high = (size_t *)malloc(n * sizeof(size_t));
  s->leader = (size_t *)malloc(n * sizeof(size_t));
  s->calls = (size_t *)malloc((n + 1) * sizeof(size_t));
  s->owner = (size_t *)malloc(n * sizeof(size_t));
  s->open = (size_t *)malloc(n * sizeof(size_t));
  s->at = (size_t *)malloc(uses * sizeof(size_t));
  s->values = (long long *)malloc(uses * sizeof(long long));
  s->regs = (MirVregId *)malloc(uses * sizeof(MirVregId));
  s->out = (MirInst *)malloc((n + uses) * sizeof(MirInst));
  s->loops = (MirWideLoop *)malloc(n * sizeof(MirWideLoop));
  return s->low && s->high && s->reach_low && s->reach_high && s->leader && s->calls && s->owner && s->open && s->at && s->values &&
         s->regs && s->out && s->loops;
}

static void mir_wide_note(const MirFunction *fn, size_t *low, size_t *high, const char *sym,
                          size_t from_low, size_t from_high) {
  size_t t = mir_label_index(fn, sym);
  if (t == (size_t)-1) {
    return;
  }
  if (low[t] == (size_t)-1 || from_low < low[t]) {
    low[t] = from_low;
  }
  if (high[t] == (size_t)-1 || from_high > high[t]) {
    high[t] = from_high;
  }
}

static void mir_wide_note_targets(const MirFunction *fn, size_t i, size_t *low, size_t *high,
                                  size_t from_low, size_t from_high) {
  const MirInst *in = &fn->insns[i];
  if (mir_op_has(in->op, MIR_OPF_LABEL_BRANCH) && in->dst.kind == MIR_OPK_LABEL &&
      in->dst.sym) {
    mir_wide_note(fn, low, high, in->dst.sym, from_low, from_high);
  }
  if (in->op == MIR_JMP_TABLE && in->aux) {
    const MirJumpTable *table = (const MirJumpTable *)in->aux;
    for (size_t k = 0; k < table->count; k++) {
      if (table->labels[k]) {
        mir_wide_note(fn, low, high, table->labels[k], from_low, from_high);
      }
    }
  }
}

static int mir_wide_jumped_block(const MirFunction *fn, const MirWideScratch *s, size_t i) {
  size_t a = s->leader[i];
  if (a == (size_t)-1 || a == 0 || s->low[a] == (size_t)-1 || s->calls[i + 1] != s->calls[a]) {
    return 0;
  }
  MirOpcode before = fn->insns[a - 1].op;
  return before == MIR_JMP || before == MIR_RET || before == MIR_TRAP;
}

static void mir_wide_scan_branches(const MirFunction *fn, MirWideScratch *s) {
  size_t n = fn->insn_count;
  size_t leader = (size_t)-1;
  s->calls[0] = 0;
  for (size_t i = 0; i < n; i++) {
    s->low[i] = (size_t)-1;
    s->high[i] = (size_t)-1;
    s->reach_low[i] = (size_t)-1;
    s->reach_high[i] = (size_t)-1;
    s->owner[i] = (size_t)-1;
  }
  for (size_t i = 0; i < n; i++) {
    const MirInst *in = &fn->insns[i];
    s->calls[i + 1] = s->calls[i] + (mir_op_has(in->op, MIR_OPF_CALL_BARRIER) ? 1u : 0u);
    leader = in->op == MIR_LABEL ? i : leader;
    s->leader[i] = leader;
    mir_wide_note_targets(fn, i, s->low, s->high, i, i);
  }
  for (size_t i = 0; i < n; i++) {
    if (mir_wide_jumped_block(fn, s, i)) {
      size_t a = s->leader[i];
      mir_wide_note_targets(fn, i, s->reach_low, s->reach_high, s->low[a], s->high[a]);
    } else {
      mir_wide_note_targets(fn, i, s->reach_low, s->reach_high, i, i);
    }
  }
}

static int mir_wide_single_entry(const MirWideScratch *s, size_t lo, size_t hi) {
  for (size_t k = lo + 1; k <= hi; k++) {
    if (s->reach_low[k] != (size_t)-1 && (s->reach_low[k] < lo || s->reach_high[k] > hi)) {
      return 0;
    }
  }
  return 1;
}

static size_t mir_wide_find_loops(const MirFunction *fn, MirWideScratch *s) {
  size_t count = 0;
  size_t depth = 0;
  for (size_t h = 0; h < fn->insn_count; h++) {
    if (s->reach_high[h] == (size_t)-1 || s->reach_high[h] <= h || s->reach_low[h] < h) {
      continue;
    }
    MirWideLoop *loop = &s->loops[count];
    loop->head = h;
    loop->end = s->reach_high[h];
    loop->insert = mir_preheader_insert_index(fn, h);
    loop->target = (size_t)-1;
    loop->uses = 0;
    while (depth > 0 && s->loops[s->open[depth - 1]].end < h) {
      depth--;
    }
    size_t parent = (size_t)-1;
    if (depth > 0 && s->loops[s->open[depth - 1]].end >= loop->end) {
      parent = s->open[depth - 1];
    }
    if (mir_insert_point_is_reached(fn, loop->insert) &&
        s->calls[loop->end + 1] == s->calls[loop->insert] &&
        mir_wide_single_entry(s, loop->insert, loop->end)) {
      loop->target = count;
      if (parent != (size_t)-1 && s->loops[parent].target != (size_t)-1) {
        loop->target = s->loops[parent].target;
      }
    }
    for (size_t k = loop->head; k <= loop->end; k++) {
      s->owner[k] = count;
    }
    s->open[depth++] = count;
    count++;
  }
  return count;
}

static size_t mir_wide_use_target(const MirFunction *fn, const MirWideScratch *s, size_t i) {
  if (s->owner[i] == (size_t)-1 || !mir_wide_imm_use(&fn->insns[i])) {
    return (size_t)-1;
  }
  return s->loops[s->owner[i]].target;
}

static void mir_wide_group_uses(const MirFunction *fn, MirWideScratch *s, size_t loops) {
  for (size_t i = 0; i < fn->insn_count; i++) {
    size_t t = mir_wide_use_target(fn, s, i);
    if (t != (size_t)-1) {
      s->loops[t].uses++;
    }
  }
  size_t offset = 0;
  for (size_t l = 0; l < loops; l++) {
    s->loops[l].first = offset;
    offset += s->loops[l].uses;
    s->loops[l].uses = 0;
  }
  for (size_t i = 0; i < fn->insn_count; i++) {
    size_t t = mir_wide_use_target(fn, s, i);
    if (t != (size_t)-1) {
      s->at[s->loops[t].first + s->loops[t].uses++] = i;
    }
  }
}

static int mir_wide_compare(const void *left, const void *right) {
  long long a = *(const long long *)left;
  long long b = *(const long long *)right;
  return a < b ? -1 : a > b;
}

static size_t mir_wide_unique(long long *values, size_t count) {
  qsort(values, count, sizeof(long long), mir_wide_compare);
  size_t kept = 0;
  for (size_t k = 0; k < count; k++) {
    if (kept == 0 || values[kept - 1] != values[k]) {
      values[kept++] = values[k];
    }
  }
  return kept;
}

static long long mir_wide_negate(long long value) {
  return (long long)(0ULL - (unsigned long long)value);
}

static size_t mir_wide_find(const long long *values, size_t count, long long value) {
  const long long *hit =
      (const long long *)bsearch(&value, values, count, sizeof(long long), mir_wide_compare);
  return hit ? (size_t)(hit - values) : (size_t)-1;
}

static size_t mir_wide_loop_values(const MirFunction *fn, const size_t *at, size_t uses,
                                   long long *values) {
  size_t count = 0;
  for (size_t k = 0; k < uses; k++) {
    if (fn->insns[at[k]].op != MIR_SUB) {
      values[count++] = fn->insns[at[k]].b.imm;
    }
  }
  size_t plain = mir_wide_unique(values, count);
  count = plain;
  for (size_t k = 0; k < uses; k++) {
    long long value = fn->insns[at[k]].b.imm;
    if (fn->insns[at[k]].op == MIR_SUB &&
        mir_wide_find(values, plain, mir_wide_negate(value)) == (size_t)-1) {
      values[count++] = value;
    }
  }
  return mir_wide_unique(values, count);
}

static void mir_wide_rewrite(MirInst *in, const long long *values, const MirVregId *regs,
                             size_t count) {
  size_t k = mir_wide_find(values, count, in->b.imm);
  if (k == (size_t)-1 && in->op == MIR_SUB) {
    k = mir_wide_find(values, count, mir_wide_negate(in->b.imm));
    in->op = MIR_ADD;
  }
  in->b = mir_op_vreg(regs[k]);
}

static size_t mir_wide_plan(MirFunction *fn, MirWideScratch *s, size_t loops, size_t *before) {
  size_t loads = 0;
  for (size_t l = 0; l < loops; l++) {
    const MirWideLoop *loop = &s->loops[l];
    if (loop->uses == 0) {
      continue;
    }
    long long *values = &s->values[loads];
    MirVregId *regs = &s->regs[loads];
    size_t count = mir_wide_loop_values(fn, &s->at[loop->first], loop->uses, values);
    for (size_t k = 0; k < count; k++) {
      regs[k] = mir_new_vreg(fn, MIR_RC_GP, 8);
      if (regs[k] == MIR_VREG_NONE) {
        return (size_t)-1;
      }
      before[loads + k] = loop->insert;
    }
    for (size_t k = 0; k < loop->uses; k++) {
      mir_wide_rewrite(&fn->insns[s->at[loop->first + k]], values, regs, count);
    }
    loads += count;
  }
  return loads;
}

static void mir_wide_place_loads(MirFunction *fn, MirWideScratch *s, const size_t *before,
                                 size_t loads) {
  size_t w = 0;
  size_t k = 0;
  for (size_t i = 0; i < fn->insn_count; i++) {
    for (; k < loads && before[k] == i; k++) {
      MirInst *load = &s->out[w++];
      memset(load, 0, sizeof(*load));
      load->op = MIR_MOV;
      load->dst = mir_op_vreg(s->regs[k]);
      load->a = mir_op_imm(s->values[k]);
      load->b = mir_op_none();
      load->width = 8;
      load->ir_index = -1;
    }
    s->out[w++] = fn->insns[i];
  }
  free(fn->insns);
  fn->insns = s->out;
  fn->insn_count = w;
  fn->insn_capacity = w;
  s->out = NULL;
}

static void mir_hoist_wide_immediates(MirFunction *fn) {
  if (!fn || fn->insn_count == 0) {
    return;
  }
  size_t uses = 0;
  for (size_t i = 0; i < fn->insn_count; i++) {
    uses += (size_t)mir_wide_imm_use(&fn->insns[i]);
  }
  if (uses == 0) {
    return;
  }
  MirWideScratch s;
  size_t *before = (size_t *)malloc(uses * sizeof(size_t));
  if (!mir_wide_scratch_init(&s, fn->insn_count, uses) || !before) {
    mir_wide_scratch_free(&s);
    free(before);
    return;
  }
  mir_wide_scan_branches(fn, &s);
  size_t loops = mir_wide_find_loops(fn, &s);
  mir_wide_group_uses(fn, &s, loops);
  size_t loads = mir_wide_plan(fn, &s, loops, before);
  if (loads != (size_t)-1 && loads > 0) {
    mir_wide_place_loads(fn, &s, before, loads);
    memo_generation++;
  }
  mir_wide_scratch_free(&s);
  free(before);
}

static void mir_thread_branch_over_jump(MirFunction *fn) {
  if (!fn || fn->insn_count < 3) {
    return;
  }
  for (size_t p = 0; p + 2 < fn->insn_count; p++) {
    MirInst *br = &fn->insns[p];
    MirInst *jmp = &fn->insns[p + 1];
    const MirInst *label = &fn->insns[p + 2];
    if ((br->op != MIR_JCC && br->op != MIR_CMPBR && br->op != MIR_FCMPBR) ||
        br->dst.kind != MIR_OPK_LABEL || !br->dst.sym) {
      continue;
    }
    if (jmp->op != MIR_JMP || jmp->dst.kind != MIR_OPK_LABEL || !jmp->dst.sym) {
      continue;
    }
    if (label->op != MIR_LABEL || label->dst.kind != MIR_OPK_LABEL ||
        !label->dst.sym || strcmp(label->dst.sym, br->dst.sym) != 0 ||
        strcmp(jmp->dst.sym, br->dst.sym) == 0) {
      continue;
    }
    br->cc ^= 1;
    br->dst = jmp->dst;
    memset(jmp, 0, sizeof(*jmp));
    jmp->op = MIR_NOP;
    jmp->ir_index = -1;
  }
}

static void mir_sink_cold_exits(MirFunction *fn) {
  if (!fn || fn->insn_count < 4) {
    return;
  }
  MirOpcode last = fn->insns[fn->insn_count - 1].op;
  if (last != MIR_RET && last != MIR_JMP && last != MIR_TRAP) {
    return;
  }

  typedef struct {
    size_t p;
    size_t lo, hi;
    char *label;
  } Sink;
  Sink *sinks = NULL;
  size_t nsink = 0, cap = 0;
  char *moved = (char *)calloc(fn->insn_count, 1);
  if (!moved) {
    return;
  }
  MirBackEdge *back_edges = NULL;
  size_t back_edge_count = mir_collect_back_edges(fn, &back_edges);

  for (size_t p = 0; p + 1 < fn->insn_count; p++) {
    const MirInst *br = &fn->insns[p];
    if (br->op != MIR_CMPBR || br->dst.kind != MIR_OPK_LABEL || !br->dst.sym) {
      continue;
    }
    size_t q = mir_label_index(fn, br->dst.sym);
    if (q == (size_t)-1 || q < p + 2) {
      continue;
    }
    if (q - 1 - p > 16) {
      continue;
    }
    int ok = 1;
    for (size_t r = p + 1; r < q; r++) {
      MirOpcode op = fn->insns[r].op;
      if (op == MIR_LABEL || mir_op_has(op, MIR_OPF_CONDITIONAL_BRANCH)) {
        ok = 0;
        break;
      }
      if ((op == MIR_RET || op == MIR_JMP) && r != q - 1) {
        ok = 0;
        break;
      }
    }
    if (!ok) {
      continue;
    }
    MirOpcode tail = fn->insns[q - 1].op;
    size_t loop_lo = 0, loop_hi = 0;
    if (!mir_enclosing_loop_from(back_edges, back_edge_count, p, &loop_lo,
                                 &loop_hi)) {
      continue;
    }
    int arm_calls = 0;
    for (size_t r = p + 1; r < q; r++) {
      if (fn->insns[r].op == MIR_CALL) {
        arm_calls = 1;
        break;
      }
    }
    int arm_is_cold = 0;
    if (arm_calls) {
      continue;
    }
    if (tail == MIR_RET) {
      arm_is_cold = 1;
    } else if (tail == MIR_JMP) {
      if (br->cc == 0x85 && br->b.kind == MIR_OPK_IMM) {
        arm_is_cold = 1;
      } else {
        const MirInst *out_jmp = &fn->insns[q - 1];
        size_t t = (out_jmp->dst.kind == MIR_OPK_LABEL && out_jmp->dst.sym)
                       ? mir_label_index(fn, out_jmp->dst.sym)
                       : (size_t)-1;
        arm_is_cold = t != (size_t)-1 && (t < loop_lo || t > loop_hi);
      }
    }
    if (!arm_is_cold) {
      continue;
    }

    char buf[32];
    snprintf(buf, sizeof(buf), ".mcsink_%zu", nsink);
    char *name = mettle_strdup(buf);
    if (!name) {
      continue;
    }
    if (fn->owned_sym_count >= fn->owned_sym_capacity) {
      size_t nc = fn->owned_sym_capacity ? fn->owned_sym_capacity * 2 : 4;
      char **grown = (char **)realloc(fn->owned_syms, nc * sizeof(char *));
      if (!grown) {
        free(name);
        continue;
      }
      fn->owned_syms = grown;
      fn->owned_sym_capacity = nc;
    }
    fn->owned_syms[fn->owned_sym_count++] = name;

    if (nsink >= cap) {
      size_t nc = cap ? cap * 2 : 4;
      Sink *grown = (Sink *)realloc(sinks, nc * sizeof(Sink));
      if (!grown) {
        break;
      }
      sinks = grown;
      cap = nc;
    }
    sinks[nsink].p = p;
    sinks[nsink].lo = p + 1;
    sinks[nsink].hi = q;
    sinks[nsink].label = name;
    nsink++;
    for (size_t r = p + 1; r < q; r++) {
      moved[r] = 1;
    }
  }

  if (nsink == 0) {
    free(moved);
    free(back_edges);
    free(sinks);
    return;
  }

  size_t total = fn->insn_count + nsink;
  MirInst *out = (MirInst *)malloc(total * sizeof(MirInst));
  if (!out) {
    free(moved);
    free(back_edges);
    free(sinks);
    return;
  }
  size_t w = 0;
  for (size_t i = 0; i < fn->insn_count; i++) {
    if (moved[i]) {
      continue;
    }
    out[w] = fn->insns[i];
    for (size_t s = 0; s < nsink; s++) {
      if (sinks[s].p == i) {
        out[w].cc = (unsigned char)(out[w].cc ^ 1u);
        out[w].dst = mir_op_label(sinks[s].label);
        break;
      }
    }
    w++;
  }
  for (size_t s = 0; s < nsink; s++) {
    MirInst lbl;
    memset(&lbl, 0, sizeof(lbl));
    lbl.op = MIR_LABEL;
    lbl.dst = mir_op_label(sinks[s].label);
    lbl.ir_index = -1;
    out[w++] = lbl;
    for (size_t r = sinks[s].lo; r < sinks[s].hi; r++) {
      out[w++] = fn->insns[r];
    }
  }

  free(fn->insns);
  fn->insns = out;
  fn->insn_count = w;
  fn->insn_capacity = total;
  free(moved);
  free(back_edges);
  free(sinks);
}

static int mir_emit_volatile_global_reads(MirFunction *fn, CodeGenerator *g,
                                          MirNameMap *map,
                                          const IRInstruction *in,
                                          const MirAddrFold *fold,
                                          const MirGlobalWriteback *wb) {
  const IROperand *reads[5];
  size_t count = 0;
  reads[count++] = &in->lhs;
  reads[count++] = &in->rhs;
  if (in->op == IR_OP_STORE) {
    reads[count++] = &in->dest;
  }
  if (fold && fold->valid) {
    reads[count++] = &fold->base;
    reads[count++] = &fold->index;
  }
  for (size_t k = 0; k < count + in->argument_count; k++) {
    const IROperand *op =
        k < count ? reads[k] : &in->arguments[k - count];
    const char *name = op->name;
    if (op->kind != IR_OPERAND_SYMBOL || !name ||
        (in->op == IR_OP_ADDRESS_OF && op == &in->lhs) ||
        (!mir_global_is_uncached(wb, name) &&
         !mir_name_is_volatile_global_scalar(g, name))) {
      continue;
    }
    if (!mir_emit_global_reload_names(fn, g, map, &name, 1)) {
      return 0;
    }
  }
  return 1;
}

static int mir_emit_volatile_global_write(MirFunction *fn, CodeGenerator *g,
                                          MirNameMap *map,
                                          const IRInstruction *in,
                                          const MirGlobalWriteback *wb) {
  const char *name = in->dest.name;
  if (in->op == IR_OP_STORE || in->op == IR_OP_DECLARE_LOCAL ||
      in->dest.kind != IR_OPERAND_SYMBOL || !name ||
      (!mir_global_is_uncached(wb, name) &&
       !mir_name_is_volatile_global_scalar(g, name))) {
    return 1;
  }
  return mir_emit_global_flush_names(fn, g, map, &name, 1);
}

static int mir_name_list_add(const char ***names, size_t *count, size_t *cap,
                             const char *name) {
  if (*count >= *cap) {
    size_t grown_cap = *cap ? *cap * 2 : 4;
    const char **grown =
        (const char **)realloc(*names, grown_cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    *names = grown;
    *cap = grown_cap;
  }
  (*names)[(*count)++] = name;
  return 1;
}

static int mir_name_list_has(const char *const *names, size_t count,
                             const char *name) {
  for (size_t j = 0; j < count; j++) {
    if (strcmp(names[j], name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int mir_bind_parameter(MirFunction *fn, CodeGenerator *generator,
                              const IRFunction *ir_function, MirNameMap *map,
                              size_t index) {
  MirParam *param = &fn->params[fn->param_count];
  const MtlcType *pt = code_generator_binary_get_resolved_type(
      generator,
      ir_function->parameter_types ? ir_function->parameter_types[index] : NULL,
      0);
  int float_bits = pt ? code_generator_binary_resolved_type_float_bits(pt) : 0;
  int is_aggregate = pt && code_generator_type_is_aggregate(pt);
  int width = float_bits
                  ? float_bits / 8
                  : (pt ? code_generator_binary_resolved_type_scalar_size(pt)
                        : 8);
  MirVregId v;

  if (is_aggregate ||
      (!float_bits && width != 1 && width != 2 && width != 4 && width != 8)) {
    width = 8;
  }
  v = mir_name_map_get_or_add(map, fn, ir_function->parameter_names[index], 0,
                              float_bits ? MIR_RC_XMM : MIR_RC_GP,
                              float_bits ? width : 8);
  if (v == MIR_VREG_NONE) {
    return 0;
  }
  param->vreg = v;
  param->arg_index = (int)index;
  param->width = width;
  param->is_float = float_bits ? 1 : 0;
  param->is_signed =
      (!is_aggregate && pt)
          ? code_generator_binary_resolved_type_is_signed_integer(pt)
          : 0;
  mir_sysv_bind_param(generator, ir_function->name, pt, param);
  if (param->sysv_eightbytes > 0) {
    MirVregId storage = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (storage == MIR_VREG_NONE) {
      return 0;
    }
    fn->vregs[storage].address_taken = 1;
    fn->vregs[storage].home_bytes = (param->sysv_size + 15) & ~15;
    param->sysv_storage = storage;
  }
  fn->param_count++;
  return 1;
}

static int mir_bind_return(MirFunction *fn, CodeGenerator *generator,
                           const IRFunction *ir_function) {
  const MtlcType *rt = code_generator_binary_get_resolved_type(
      generator, ir_function->return_type_name, 1);
  BinarySysvAggregate aggregate;
  int float_bits;

  if (mir_sysv_returns_in_registers(generator, ir_function, &aggregate)) {
    fn->returns_sysv_registers = 1;
    fn->sysv_return_eightbytes = (int)aggregate.eightbyte_count;
    fn->sysv_return_size = (int)aggregate.size;
    for (size_t e = 0; e < aggregate.eightbyte_count && e < 2; e++) {
      fn->sysv_return_sse[e] = aggregate.classes[e] == BINARY_EIGHTBYTE_SSE;
    }
    return 1;
  }
  if (!rt) {
    return 1;
  }
  if (code_generator_type_is_aggregate(rt)) {
    if (code_generator_abi_classify(rt) != ABI_PASS_INDIRECT) {
      return 1;
    }
    fn->returns_indirect = 1;
    fn->indirect_return_size = (int)code_generator_abi_type_size(rt);
    fn->indirect_return_vreg = mir_new_vreg(fn, MIR_RC_GP, 8);
    return fn->indirect_return_vreg != MIR_VREG_NONE;
  }
  float_bits = code_generator_binary_resolved_type_float_bits(rt);
  if (float_bits) {
    fn->float_return_bits = float_bits;
    return 1;
  }
  {
    int width = code_generator_binary_resolved_type_scalar_size(rt);
    if (width == 1 || width == 2 || width == 4) {
      fn->scalar_return_width = width;
      fn->scalar_return_signed =
          code_generator_binary_resolved_type_is_signed_integer(rt);
    }
  }
  return 1;
}

static const IROperand *mir_instruction_operand(const IRInstruction *in,
                                                int k) {
  if (k == 0) {
    return &in->dest;
  }
  if (k == 1) {
    return &in->lhs;
  }
  if (k == 2) {
    return &in->rhs;
  }
  return (size_t)(k - 3) < in->argument_count ? &in->arguments[k - 3] : NULL;
}

static int mir_cache_global_operand(MirFunction *fn, CodeGenerator *generator,
                                    MirNameMap *map, const IRInstruction *in,
                                    const IROperand *op,
                                    MirGlobalWriteback *wb,
                                    size_t *all_cap) {
  const CgSym *sym;
  int size;
  int float_bits;
  MirVregId v;

  if (in->op == IR_OP_ADDRESS_OF && op == &in->lhs) {
    return 1;
  }
  if (op->kind != IR_OPERAND_SYMBOL || !op->name ||
      mir_global_is_uncached(wb, op->name) ||
      mir_name_map_has(map, op->name) ||
      !mir_name_is_global_scalar(generator, op->name)) {
    return 1;
  }
  sym = code_generator_lookup_symbol(generator, op->name);
  size = sym ? code_generator_binary_resolved_type_scalar_size(sym->type) : 0;
  if (size != 1 && size != 2 && size != 4 && size != 8) {
    return 1;
  }
  float_bits = code_generator_binary_resolved_type_float_bits(sym->type);
  v = mir_name_map_get_or_add(map, fn, op->name, 0,
                              float_bits ? MIR_RC_XMM : MIR_RC_GP,
                              float_bits ? float_bits / 8 : 8);
  if (v == MIR_VREG_NONE ||
      !mir_emit1(fn, MIR_LOAD_GLOBAL, mir_op_vreg(v), mir_op_symbol(op->name),
                 mir_op_none(), size,
                 code_generator_binary_resolved_type_is_signed_integer(
                     sym->type)
                     ? 0
                     : 1,
                 0)) {
    return 0;
  }
  return mir_name_list_add(&wb->all, &wb->all_count, all_cap, op->name);
}

static int mir_cache_globals(MirFunction *fn, CodeGenerator *generator,
                             const IRFunction *ir_function, MirNameMap *map,
                             MirGlobalWriteback *wb, size_t *dirty_cap,
                             size_t *all_cap) {
  for (size_t i = 0; i < ir_function->instruction_count; i++) {
    const IRInstruction *in = &ir_function->instructions[i];

    if (mir_instruction_assigns_symbol(in) &&
        !mir_global_is_uncached(wb, in->dest.name) &&
        mir_name_is_global_scalar(generator, in->dest.name) &&
        !mir_name_list_has(wb->names, wb->count, in->dest.name) &&
        !mir_name_list_add(&wb->names, &wb->count, dirty_cap, in->dest.name)) {
      return 0;
    }
    for (int k = 0;; k++) {
      const IROperand *op = mir_instruction_operand(in, k);
      if (!op) {
        break;
      }
      if (!mir_cache_global_operand(fn, generator, map, in, op, wb, all_cap)) {
        return 0;
      }
    }
  }
  return 1;
}

#define MIR_GLOBAL_CACHE_MAX_DEPTH 6

typedef struct {
  const char *name;
  unsigned long long weight;
  int written;
} MirGlobalUse;

static unsigned long long *mir_instruction_loop_weights(
    const IRFunction *ir_function) {
  size_t n = ir_function->instruction_count;
  size_t capacity = 16;
  const char **labels;
  size_t *at;
  int *delta;
  unsigned long long *weights;
  int depth = 0;

  while (capacity < n * 2 + 2) {
    capacity *= 2;
  }
  labels = (const char **)calloc(capacity, sizeof(*labels));
  at = (size_t *)calloc(capacity, sizeof(*at));
  delta = (int *)calloc(n + 1, sizeof(*delta));
  weights = (unsigned long long *)calloc(n + 1, sizeof(*weights));
  if (!labels || !at || !delta || !weights) {
    free(labels);
    free(at);
    free(delta);
    free(weights);
    return NULL;
  }
  for (size_t i = 0; i < n; i++) {
    const IRInstruction *in = &ir_function->instructions[i];
    if (in->op == IR_OP_LABEL && in->text) {
      size_t slot = (size_t)mettle_fnv1a_hash(in->text) & (capacity - 1);
      while (labels[slot]) {
        slot = (slot + 1) & (capacity - 1);
      }
      labels[slot] = in->text;
      at[slot] = i;
    }
  }
  for (size_t i = 0; i < n; i++) {
    const IRInstruction *in = &ir_function->instructions[i];
    if ((in->op == IR_OP_JUMP || in->op == IR_OP_BRANCH_ZERO ||
         in->op == IR_OP_BRANCH_EQ) &&
        in->text) {
      size_t slot = (size_t)mettle_fnv1a_hash(in->text) & (capacity - 1);
      while (labels[slot] && strcmp(labels[slot], in->text) != 0) {
        slot = (slot + 1) & (capacity - 1);
      }
      if (labels[slot] && at[slot] <= i) {
        delta[at[slot]]++;
        delta[i + 1]--;
      }
    }
  }
  for (size_t i = 0; i < n; i++) {
    int clamped;
    depth += delta[i];
    clamped = depth > MIR_GLOBAL_CACHE_MAX_DEPTH ? MIR_GLOBAL_CACHE_MAX_DEPTH
                                                 : depth;
    weights[i] = 1ull << (clamped * 3);
  }
  free(labels);
  free(at);
  free(delta);
  return weights;
}

static MirGlobalUse *mir_global_use_slot(MirGlobalUse *table, size_t mask,
                                         const char *name) {
  size_t slot = (size_t)mettle_fnv1a_hash(name) & mask;
  while (table[slot].name && strcmp(table[slot].name, name) != 0) {
    slot = (slot + 1) & mask;
  }
  table[slot].name = name;
  return &table[slot];
}

static int mir_choose_uncached_globals(CodeGenerator *generator,
                                       IRFunction *ir_function,
                                       const MirNameMap *map,
                                       MirGlobalWriteback *wb) {
  size_t n = ir_function->instruction_count;
  size_t capacity = 16;
  size_t chosen = 0;
  unsigned long long calls = 0;
  unsigned long long writing_calls = 0;
  unsigned long long *weights;
  MirGlobalUse *uses;
  const char **set;

  for (size_t i = 0; i < n; i++) {
    if (ir_function->instructions[i].op == IR_OP_INLINE_ASM) {
      return 1;
    }
  }
  while (capacity < n * 8 + 2) {
    capacity *= 2;
  }
  weights = mir_instruction_loop_weights(ir_function);
  uses = (MirGlobalUse *)calloc(capacity, sizeof(*uses));
  if (!weights || !uses) {
    free(weights);
    free(uses);
    return 0;
  }
  for (size_t i = 0; i < n; i++) {
    const IRInstruction *in = &ir_function->instructions[i];
    if (in->op == IR_OP_CALL || in->op == IR_OP_CALL_INDIRECT) {
      calls += weights[i];
      if (mir_call_may_write_globals(generator, ir_function, i, in)) {
        writing_calls += weights[i];
      }
    }
    for (int k = 0;; k++) {
      const IROperand *op = mir_instruction_operand(in, k);
      if (!op) {
        break;
      }
      if (op->kind == IR_OPERAND_SYMBOL && op->name &&
          !(in->op == IR_OP_ADDRESS_OF && op == &in->lhs) &&
          !mir_name_map_has(map, op->name) &&
          mir_name_is_global_scalar(generator, op->name)) {
        MirGlobalUse *use = mir_global_use_slot(uses, capacity - 1, op->name);
        use->weight += weights[i];
        if (op == &in->dest && in->op != IR_OP_STORE) {
          use->written = 1;
        }
      }
    }
  }
  free(weights);
  if (calls == 0) {
    free(uses);
    return 1;
  }
  set = (const char **)calloc(capacity, sizeof(*set));
  if (!set) {
    free(uses);
    return 0;
  }
  for (size_t i = 0; i < capacity; i++) {
    if (uses[i].name &&
        uses[i].weight <= writing_calls + (uses[i].written ? calls : 0)) {
      size_t slot = (size_t)mettle_fnv1a_hash(uses[i].name) & (capacity - 1);
      while (set[slot]) {
        slot = (slot + 1) & (capacity - 1);
      }
      set[slot] = uses[i].name;
      chosen++;
    }
  }
  free(uses);
  if (chosen == 0) {
    free(set);
    return 1;
  }
  wb->uncached = set;
  wb->uncached_mask = capacity - 1;
  return 1;
}

#define MIR_GLOBAL_SHADOW_MAX 4

static unsigned long long mir_globals_assigned_in_loops(
    const IRFunction *ir_function, const MirGlobalWriteback *wb,
    const unsigned long long *weights) {
  unsigned long long in_loop = 0;

  for (size_t i = 0; i < ir_function->instruction_count; i++) {
    const IRInstruction *in = &ir_function->instructions[i];
    if (weights[i] <= 1 || !mir_instruction_assigns_symbol(in)) {
      continue;
    }
    for (size_t j = 0; j < wb->count && j < 64; j++) {
      if (strcmp(wb->names[j], in->dest.name) == 0) {
        in_loop |= 1ull << j;
        break;
      }
    }
  }
  return in_loop;
}

static int mir_shadow_loop_assigned_globals(MirFunction *fn,
                                            CodeGenerator *generator,
                                            const IRFunction *ir_function,
                                            MirNameMap *map,
                                            MirGlobalWriteback *wb) {
  unsigned long long *weights;
  unsigned long long wanted;
  int chosen = 0;

  if (!wb->through || wb->through_all) {
    return 1;
  }
  weights = mir_instruction_loop_weights(ir_function);
  if (!weights) {
    return 0;
  }
  wanted = wb->through & mir_globals_assigned_in_loops(ir_function, wb, weights);
  free(weights);
  for (size_t j = 0; j < wb->count && j < 64; j++) {
    const CgSym *s = code_generator_lookup_symbol(generator, wb->names[j]);
    MirVregId v;

    if (chosen >= MIR_GLOBAL_SHADOW_MAX || !((wanted >> j) & 1ull) || !s ||
        code_generator_binary_resolved_type_float_bits(s->type)) {
      continue;
    }
    v = mir_name_map_get_or_add(map, fn, wb->names[j], 0, MIR_RC_GP, 8);
    wb->shadow[j] = mir_new_vreg(fn, MIR_RC_GP, 8);
    if (v == MIR_VREG_NONE || wb->shadow[j] == MIR_VREG_NONE ||
        !mir_emit1(fn, MIR_MOV, mir_op_vreg(wb->shadow[j]), mir_op_vreg(v),
                   mir_op_none(), 8, 0, 0)) {
      return 0;
    }
    wb->through &= ~(1ull << j);
    wb->shadowed |= 1ull << j;
    chosen++;
  }
  return 1;
}

static int mir_writeback_add_at(MirGlobalWriteback *wb, size_t *cap,
                                const char *name) {
  for (size_t j = 0; j < wb->at_count; j++) {
    if (strcmp(wb->at[j], name) == 0) {
      return 1;
    }
  }
  if (wb->at_count >= *cap) {
    size_t nc = *cap ? *cap * 2 : 4;
    const char **grown = (const char **)realloc(wb->at, nc * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    wb->at = grown;
    *cap = nc;
  }
  wb->at[wb->at_count++] = name;
  return 1;
}

static int mir_collect_aliased_globals(CodeGenerator *generator,
                                       const IRFunction *ir_function,
                                       const MirNameMap *map,
                                       MirGlobalWriteback *wb,
                                       size_t *at_cap) {
  for (size_t i = 0; i < ir_function->instruction_count; i++) {
    const IRInstruction *in = &ir_function->instructions[i];
    if (in->op != IR_OP_ADDRESS_OF || in->lhs.kind != IR_OPERAND_SYMBOL ||
        !in->lhs.name || mir_global_is_uncached(wb, in->lhs.name) ||
        !mir_name_is_global_scalar(generator, in->lhs.name) ||
        !mir_name_map_has(map, in->lhs.name)) {
      continue;
    }
    if (mir_address_only_feeds_calls(ir_function, in)) {
      continue;
    }
    if (!mir_writeback_add_at(wb, at_cap, in->lhs.name)) {
      return 0;
    }
  }
  for (size_t i = 0; i < wb->all_count; i++) {
    if (!mir_global_address_escapes_via_initializer(generator, wb->all[i]) &&
        !mir_global_address_taken_in_module(generator, wb->all[i])) {
      continue;
    }
    if (!mir_writeback_add_at(wb, at_cap, wb->all[i])) {
      return 0;
    }
  }
  return 1;
}

static int mir_literal_fits_narrow_home(const IRInstruction *in, int width,
                                        int signed_home) {
  int bits = width * 8;

  if (in->op != IR_OP_ASSIGN || in->lhs.kind != IR_OPERAND_INT) {
    return 0;
  }
  if (signed_home) {
    return in->lhs.int_value >= -(1ll << (bits - 1)) &&
           in->lhs.int_value <= (1ll << (bits - 1)) - 1;
  }
  return in->lhs.int_value >= 0 &&
         (uint64_t)in->lhs.int_value < (1ull << bits);
}

static int mir_result_is_canonical_by_range(CodeGenerator *generator,
                                            IRFunction *ir_function, size_t at,
                                            const IRInstruction *in, int width,
                                            int signed_home,
                                            void **vr_oracle) {
  if (signed_home && generator->assume_no_signed_overflow) {
    return 1;
  }
  if (in->op != IR_OP_BINARY && in->op != IR_OP_ASSIGN) {
    return 0;
  }
  if (!*vr_oracle) {
    *vr_oracle = ir_value_range_oracle_create(ir_function);
  }
  return *vr_oracle && ir_value_range_result_is_narrow(*vr_oracle, at,
                                                       width * 8,
                                                       !signed_home);
}

static int mir_dest_takes_canonical_extend(const IRInstruction *in) {
  return in->op == IR_OP_ASSIGN || in->op == IR_OP_BINARY ||
         in->op == IR_OP_UNARY || in->op == IR_OP_CALL ||
         in->op == IR_OP_CALL_INDIRECT;
}

static int mir_emit_canonical_extend(MirFunction *fn, CodeGenerator *generator,
                                     BinaryFunctionContext *context,
                                     MirNameMap *map, IRFunction *ir_function,
                                     size_t at, const IRInstruction *in,
                                     void **vr_oracle) {
  int signed_home = 0;
  int width;
  MirOperand dest;

  if (!mir_dest_takes_canonical_extend(in) || fn->has_error) {
    return 1;
  }
  width = mir_dest_integer_narrow_width(generator, context, &in->dest,
                                        &signed_home);
  if (!width) {
    return 1;
  }
  if (mir_literal_fits_narrow_home(in, width, signed_home) ||
      mir_result_is_canonical_by_range(generator, ir_function, at, in,
                                       width, signed_home, vr_oracle)) {
    return 1;
  }
  dest = mir_value_operand(fn, generator, context, map, &in->dest);
  if (dest.kind != MIR_OPK_VREG) {
    return 1;
  }
  return mir_emit1(fn, signed_home ? MIR_MOVSX : MIR_MOVZX, dest, dest,
                   mir_op_none(), width, !signed_home, 0);
}

static int mir_call_writes_globals(CodeGenerator *generator,
                                   IRFunction *ir_function, size_t at,
                                   const IRInstruction *in) {
  if (in->op == IR_OP_INLINE_ASM) {
    return 1;
  }
  return mir_call_may_write_globals(generator, ir_function, at, in);
}

static int mir_lower_call_globals(MirFunction *fn, CodeGenerator *generator,
                                  MirNameMap *map, const IRInstruction *in,
                                  MirGlobalWriteback *wb,
                                  int writes_globals) {
  const IROperand *dest = &in->dest;
  const char *except = (dest->kind == IR_OPERAND_SYMBOL && dest->name &&
                        mir_name_is_global_scalar(generator, dest->name))
                           ? dest->name
                           : NULL;

  if (!writes_globals || wb->all_count == 0) {
    return 1;
  }
  return mir_emit_global_reloads_except(fn, generator, map, wb, except);
}

static int mir_lower_general(MirFunction *fn, CodeGenerator *generator,
                             BinaryFunctionContext *context, MirNameMap *map,
                             IRFunction *ir_function, size_t at,
                             MirGlobalWriteback *wb, void **vr_oracle) {
  const IRInstruction *in = &ir_function->instructions[at];
  int is_call = in->op == IR_OP_CALL || in->op == IR_OP_CALL_INDIRECT ||
                in->op == IR_OP_INLINE_ASM;
  int writes_globals =
      is_call ? mir_call_writes_globals(generator, ir_function, at, in) : 0;

  if (is_call && wb->all_count > 0 &&
      !mir_emit_global_writebacks(fn, generator, map, wb)) {
    return 0;
  }
  if (!mir_lower_instruction(fn, generator, context, map, in, wb) ||
      !mir_emit_volatile_global_write(fn, generator, map, in, wb)) {
    return 0;
  }
  if (is_call &&
      !mir_lower_call_globals(fn, generator, map, in, wb, writes_globals)) {
    return 0;
  }
  return mir_emit_canonical_extend(fn, generator, context, map, ir_function, at,
                                   in, vr_oracle);
}

static int mir_lower_at(MirFunction *fn, CodeGenerator *generator,
                        BinaryFunctionContext *context, MirNameMap *map,
                        IRFunction *ir_function, size_t *at,
                        const MirAddrFold *folds, MirGlobalWriteback *wb,
                        void **vr_oracle) {
  const IRInstruction *in = &ir_function->instructions[*at];

  if (!mir_emit_volatile_global_reads(fn, generator, map, in, &folds[*at], wb)) {
    return 0;
  }
  if (folds[*at].valid) {
    return mir_lower_folded_access(fn, generator, context, map, in,
                                   &folds[*at]) &&
           mir_emit_volatile_global_write(fn, generator, map, in, wb);
  }
  if (mir_fuses_compare_branch(generator, ir_function, *at, fn->temp_uses)) {
    if (!mir_lower_compare_branch(fn, generator, context, map, ir_function, in,
                                  &ir_function->instructions[*at + 1])) {
      return 0;
    }
    (*at)++;
    return 1;
  }
  return mir_lower_general(fn, generator, context, map, ir_function, *at, wb,
                           vr_oracle);
}

static int mir_dot_operand_ok(CodeGenerator *g, const IROperand *op) {
  if (!op || !op->name ||
      (op->kind != IR_OPERAND_SYMBOL && op->kind != IR_OPERAND_TEMP)) {
    return 0;
  }
  return op->kind == IR_OPERAND_TEMP || !mir_name_is_global_variable(g, op->name);
}

static int mir_dot_same_count(const IROperand *a, const IROperand *b) {
  if (a->kind != b->kind) {
    return 0;
  }
  if (a->kind == IR_OPERAND_INT) {
    return a->int_value == b->int_value;
  }
  return a->name && b->name && strcmp(a->name, b->name) == 0;
}

static int mir_dot_member(CodeGenerator *g, const IRInstruction *in) {
  return in->op == IR_OP_SIMD_DOT_F32 && in->float_bits == 32 &&
         in->arguments && in->argument_count >= 1 &&
         in->dest.kind == IR_OPERAND_SYMBOL &&
         mir_dot_operand_ok(g, &in->dest) && mir_dot_operand_ok(g, &in->lhs) &&
         mir_dot_operand_ok(g, &in->rhs) &&
         (in->arguments[0].kind == IR_OPERAND_INT ||
          mir_dot_operand_ok(g, &in->arguments[0]));
}

static int mir_dot_name_at(const IROperand *const *ops, int n,
                           const char *name) {
  for (int i = 0; i < n; i++) {
    if (strcmp(ops[i]->name, name) == 0) {
      return i;
    }
  }
  return -1;
}

static IROperand mir_dot_int(long long v) {
  IROperand o;
  memset(&o, 0, sizeof(o));
  o.kind = IR_OPERAND_INT;
  o.int_value = v;
  return o;
}

static IRInstruction *mir_build_multidot(MirFunction *fn, CodeGenerator *g,
                                         const IRFunction *ir, size_t start,
                                         size_t *last_out) {
  const IRInstruction *first = &ir->instructions[start];
  const IROperand *dests[8];
  const IROperand *arrays[6];
  int pa[8];
  int pb[8];
  int k = 0;
  int d = 0;
  size_t last = start;
  if (!mir_dot_member(g, first)) {
    return NULL;
  }
  const IROperand *count = &first->arguments[0];
  for (size_t i = start; i < ir->instruction_count && k < 8; i++) {
    const IRInstruction *in = &ir->instructions[i];
    if (in->op == IR_OP_NOP) {
      continue;
    }
    if (!mir_dot_member(g, in) || !mir_dot_same_count(&in->arguments[0], count)) {
      break;
    }
    const char *dn = in->dest.name;
    if (mir_dot_name_at(dests, k, dn) >= 0 ||
        mir_dot_name_at(arrays, d, dn) >= 0 ||
        strcmp(dn, in->lhs.name) == 0 || strcmp(dn, in->rhs.name) == 0 ||
        (count->kind != IR_OPERAND_INT && strcmp(dn, count->name) == 0) ||
        mir_dot_name_at(dests, k, in->lhs.name) >= 0 ||
        mir_dot_name_at(dests, k, in->rhs.name) >= 0) {
      break;
    }
    int ia = mir_dot_name_at(arrays, d, in->lhs.name);
    int ib = mir_dot_name_at(arrays, d, in->rhs.name);
    int extra = (ia < 0) + (ib < 0 && strcmp(in->lhs.name, in->rhs.name) != 0);
    if (d + extra > 6) {
      break;
    }
    if (ia < 0) {
      ia = d;
      arrays[d++] = &in->lhs;
    }
    if (ib < 0) {
      ib = mir_dot_name_at(arrays, d, in->rhs.name);
      if (ib < 0) {
        ib = d;
        arrays[d++] = &in->rhs;
      }
    }
    dests[k] = &in->dest;
    pa[k] = ia;
    pb[k] = ib;
    k++;
    last = i;
  }
  if (k < 2) {
    return NULL;
  }
  size_t argc = (size_t)(3 + k + d + 2 * k);
  IRInstruction *group = (IRInstruction *)calloc(1, sizeof(IRInstruction));
  IROperand *args = (IROperand *)calloc(argc, sizeof(IROperand));
  if (!mir_function_own_aux(fn, group) || !mir_function_own_aux(fn, args)) {
    return NULL;
  }
  args[0] = mir_dot_int(k);
  args[1] = mir_dot_int(d);
  args[2] = *count;
  for (int j = 0; j < k; j++) {
    args[3 + j] = *dests[j];
    args[3 + k + d + 2 * j] = mir_dot_int(pa[j]);
    args[4 + k + d + 2 * j] = mir_dot_int(pb[j]);
  }
  for (int j = 0; j < d; j++) {
    args[3 + k + j] = *arrays[j];
  }
  group->op = IR_OP_SIMD_MULTIDOT_F32;
  group->location = first->location;
  group->is_float = 1;
  group->float_bits = 32;
  group->arguments = args;
  group->argument_count = argc;
  *last_out = last;
  return group;
}

static int mir_lower_instructions(MirFunction *fn, CodeGenerator *generator,
                                  BinaryFunctionContext *context,
                                  MirNameMap *map, IRFunction *ir_function,
                                  MirGlobalWriteback *wb, void **vr_oracle) {
  char *fold_skip = NULL;
  MirAddrFold *folds = NULL;
  int ok = 1;

  if (ir_function->instruction_count == 0) {
    return 1;
  }
  fold_skip = (char *)calloc(ir_function->instruction_count, sizeof(char));
  folds = (MirAddrFold *)calloc(ir_function->instruction_count,
                                sizeof(MirAddrFold));
  if (!fold_skip || !folds) {
    free(fold_skip);
    free(folds);
    return 0;
  }
  MirTempUseIndex uses;
  if (!mir_temp_use_build(ir_function, &uses)) {
    free(fold_skip);
    free(folds);
    return 0;
  }
  mir_compute_address_folds(ir_function, &uses, fold_skip, folds);
  mir_compute_const_compare_skips(generator, context, ir_function, &uses,
                                  fold_skip);
  mir_compute_select_compare_skips(ir_function, &uses, fold_skip);
  IRInstruction **groups = (IRInstruction **)calloc(
      ir_function->instruction_count, sizeof(IRInstruction *));
  if (!groups) {
    mir_temp_use_destroy(&uses);
    free(fold_skip);
    free(folds);
    return 0;
  }
  for (size_t i = 0; i < ir_function->instruction_count; i++) {
    size_t last = i;
    if (fold_skip[i] || ir_function->instructions[i].op != IR_OP_SIMD_DOT_F32) {
      continue;
    }
    groups[i] = mir_build_multidot(fn, generator, ir_function, i, &last);
    if (fn->has_error) {
      ok = 0;
      break;
    }
    if (groups[i]) {
      for (size_t j = i + 1; j <= last; j++) {
        fold_skip[j] = 1;
      }
      i = last;
    }
  }
  fn->temp_uses = &uses;
  for (size_t i = 0; ok && i < ir_function->instruction_count; i++) {
    IROpcode op = ir_function->instructions[i].op;
    int kernel_op =
        mir_ir_kernel_index_for_op(op) >= 0 || op == IR_OP_INLINE_ASM;
    int mem_op = op == IR_OP_LOAD || op == IR_OP_STORE || kernel_op;
    int store_op = op == IR_OP_STORE || kernel_op;
    size_t first = i;

    fn->cur_ir_index = (int)i;
    if (fold_skip[i]) {
      continue;
    }
    if (mem_op && wb->at_count > 0) {
      ok = mir_emit_global_alias_flush(fn, generator, map, wb);
    }
    if (groups[i]) {
      ok = ok && mir_lower_ir_kernel(fn, generator, context, map, groups[i]);
    } else {
      ok = ok && mir_lower_at(fn, generator, context, map, ir_function, &i,
                              folds, wb, vr_oracle);
    }
    ok = ok && mir_emit_global_write_through(
                   fn, generator, map, wb, &ir_function->instructions[first]);
    if (ok && store_op && wb->at_count > 0) {
      ok = mir_emit_global_alias_reloads(fn, generator, map, wb);
    }
    if (fn->has_error) {
      ok = 0;
    }
  }
  fn->temp_uses = NULL;
  mir_temp_use_destroy(&uses);
  free(groups);
  free(fold_skip);
  free(folds);
  return ok;
}

static int mir_name_set_has(const char **set, size_t mask, const char *name) {
  size_t slot = (size_t)mettle_fnv1a_hash(name) & mask;
  while (set[slot]) {
    if (strcmp(set[slot], name) == 0) {
      return 1;
    }
    slot = (slot + 1) & mask;
  }
  return 0;
}

static int mir_mark_ir_undefined_temps(MirFunction *fn, const MirNameMap *map,
                                       const IRFunction *ir_function) {
  size_t capacity = 16;
  const char **set = NULL;
  while (capacity < ir_function->instruction_count * 2 + 2) {
    capacity *= 2;
  }
  set = (const char **)calloc(capacity, sizeof(*set));
  if (!set) {
    return 0;
  }
  for (size_t i = 0; i < ir_function->instruction_count; i++) {
    const IRInstruction *in = &ir_function->instructions[i];
    size_t slot;
    if (!ir_instruction_writes_temp(in) ||
        mir_name_set_has(set, capacity - 1, in->dest.name)) {
      continue;
    }
    slot = (size_t)mettle_fnv1a_hash(in->dest.name) & (capacity - 1);
    while (set[slot]) {
      slot = (slot + 1) & (capacity - 1);
    }
    set[slot] = in->dest.name;
  }
  for (size_t k = 0; k < map->count; k++) {
    const MirNameEntry *e = &map->items[k];
    if (e->is_temp && e->vreg >= 0 && (size_t)e->vreg < fn->vreg_count &&
        !mir_name_set_has(set, capacity - 1, e->name)) {
      fn->vregs[e->vreg].may_read_undefined = 1;
    }
  }
  free(set);
  return 1;
}

typedef struct {
  const char *name;
  int skippable;
  void (*run)(MirFunction *fn);
} MirPass;

static const MirPass MIR_PASSES[] = {
    {"mir_fuse_mov_then_extend", 1, mir_fuse_mov_then_extend},
    {"mir_fuse_extend_then_mov", 1, mir_fuse_extend_then_mov},
    {"mir_drop_dead_extensions", 1, mir_drop_dead_extensions},
    {"mir_canonicalize_commutative", 1, mir_canonicalize_commutative},
    {"mir_narrow_zero_extended_ops", 1, mir_narrow_zero_extended_ops},
    {"mir_elide_guarded_sext", 1, mir_elide_guarded_sext},
    {"mir_fold_widening_of_canonical", 1, mir_fold_widening_of_canonical},
    {"mir_fold_address_offsets", 1, mir_fold_address_offsets},
    {"mir_fold_shared_address", 1, mir_fold_shared_address},
    {"mir_fold_index_scale", 1, mir_fold_index_scale},
    {"mir_fold_indexed_address", 1, mir_fold_indexed_address},
    {"mir_cse_loads", 1, mir_cse_loads},
    {"mir_fuse_load_then_float_move", 1, mir_fuse_load_then_float_move},
    {"mir_slp_pair_f64", 1, mir_slp_pair_f64},
    {"mir_build_jump_tables", 1, mir_build_jump_tables},
    {"mir_sink_partial_loads", 1, mir_sink_partial_loads},
    {"mir_thread_known_tests", 1, mir_thread_known_tests},
    {"mir_rotate_loops", 1, mir_rotate_loops},
    {"mir_thread_branch_over_jump", 1, mir_thread_branch_over_jump},
    {"mir_fuse_bit_test_branch", 1, mir_fuse_bit_test_branch},
    {"mir_fuse_mask_test_branch", 1, mir_fuse_mask_test_branch},
    {"mir_fuse_float_set_branch", 1, mir_fuse_float_set_branch},
    {"mir_fuse_setcc_branch", 1, mir_fuse_setcc_branch},
    {"mir_place_const_pool", 0, mir_place_const_pool},
    {"mir_sink_cold_exits", 1, mir_sink_cold_exits},
    {"mir_guard_counter_wrap", 1, mir_guard_counter_wrap},
    {"mir_hoist_wide_immediates", 1, mir_hoist_wide_immediates},
};

static int mir_run_passes(MirFunction *fn) {
  int verify = mir_verify_enabled();
  if (mir_verify_sabotage_enabled()) {
    mir_verify_sabotage(fn);
  }
  if (verify && !mir_verify_structure(fn, "mir_lower", 0)) {
    return 0;
  }
  for (size_t k = 0; k < sizeof(MIR_PASSES) / sizeof(MIR_PASSES[0]); k++) {
    if (MIR_PASSES[k].skippable && ir_pass_name_is_skipped(MIR_PASSES[k].name)) {
      continue;
    }
    mettle_compiler_ctx_set_pass_name(MIR_PASSES[k].name);
    double started = cg_time_begin();
    MIR_PASSES[k].run(fn);
    cg_time_end(MIR_PASSES[k].name, started);
    if (fn->has_error) {
      return 0;
    }
    if (verify && !mir_verify_structure(fn, MIR_PASSES[k].name, 0)) {
      return 0;
    }
  }
  return 1;
}

static void mir_ice_dump_function(const void *arg, FILE *output) {
  const MirFunction *fn = (const MirFunction *)arg;
  fprintf(output, "; MIR function %s\n",
          fn->ir_function && fn->ir_function->name ? fn->ir_function->name
                                                   : "?");
  mir_function_dump(fn, output);
}

static void mir_maybe_dump_function(MirFunction *fn,
                                    const IRFunction *ir_function) {
  static MTLC_THREAD_LOCAL int dump = -1;
  static MTLC_THREAD_LOCAL const char *dump_only = NULL;

  if (dump < 0) {
    const char *env = getenv("METTLE_MIR_DUMP");
    dump = env ? 1 : 0;
    if (env && env[0] && strcmp(env, "1") != 0) {
      dump_only = env;
    }
  }
  if (!dump || (dump_only && (!ir_function->name ||
                              strcmp(ir_function->name, dump_only) != 0))) {
    return;
  }
  fprintf(stderr, "; MIR function %s\n",
          ir_function->name ? ir_function->name : "?");
  mir_function_dump(fn, stderr);
}

int code_generator_binary_emit_function_via_mir(
    CodeGenerator *generator,
    IRFunction *ir_function, BinaryFunctionContext *context) {
  MirFunction fn;
  MirNameMap map;
  void *vr_oracle = NULL;
  mir_struct_homes_begin(generator, ir_function);
  mir_temp_defs_begin(ir_function);
  if (!mir_function_is_eligible(generator, ir_function)) {
    mir_temp_defs_end();
    mir_struct_homes_end();
    return 0;
  }
  mir_function_init(&fn, context);
  fn.generator = generator;
  fn.ir_function = ir_function;
  fn.reserve_rbx = ir_function->is_interrupt ? 1 : 0;
  mettle_compiler_ice_set_backend_dump(mir_ice_dump_function, &fn);
  memset(&map, 0, sizeof(map));

  MirGlobalWriteback wb = {0};
  size_t wb_cap = 0;
  size_t wb_all_cap = 0;
  size_t wb_at_cap = 0;
  unsigned long long *dirty_masks = NULL;

  context->saved_register_count = 0;
  context->saved_xmm_count = 0;
  context->raw_frame_size = 0;
  context->frame_size = 0;
  context->return_float_bits = 0;
  {
    static MTLC_THREAD_LOCAL int fpo = -1;
    if (fpo < 0) {
      fpo = mettle_env_flag("METTLE_FPO");
    }
    context->omit_frame_pointer = fpo;
  }

  const BinaryAbi *abi = code_generator_binary_active_abi();
  for (size_t i = 0; i < ir_function->parameter_count; i++) {
    if (!mir_bind_parameter(&fn, generator, ir_function, &map, i)) {
      goto oom;
    }
  }

  if (!mir_bind_return(&fn, generator, ir_function)) {
    goto oom;
  }
  mir_sysv_demote_unfit_params(&fn, abi);

  {
    BinaryArgLocation slot_locs[MIR_PARAM_SLOTS];
    size_t slot_first[MIR_MAX_PARAMS];
    size_t slot_count = 0;
    if (!mir_param_layout(&fn, abi, slot_locs, slot_first, &slot_count)) {
      goto oom;
    }
    fn.incoming_arg_slots = slot_count;
  }

  if (!mir_choose_uncached_globals(generator, ir_function, &map, &wb) ||
      !mir_cache_globals(&fn, generator, ir_function, &map, &wb, &wb_cap,
                         &wb_all_cap)) {
    goto oom;
  }

  if (!mir_collect_aliased_globals(generator, ir_function, &map, &wb,
                                  &wb_at_cap)) {
    goto oom;
  }

  dirty_masks = mir_compute_global_dirty_masks(ir_function, &wb);
  wb.dirty = dirty_masks;
  if (!mir_shadow_loop_assigned_globals(&fn, generator, ir_function, &map,
                                        &wb)) {
    goto oom;
  }

  if (!mir_build_const_pool(&fn, generator, context, ir_function)) {
    goto oom;
  }

  mettle_compiler_ctx_set_pass_name("mir_lower");
  if (!mir_lower_instructions(&fn, generator, context, &map, ir_function, &wb,
                             &vr_oracle)) {
    goto oom;
  }

  if (mir_verify_enabled() &&
      !mir_mark_ir_undefined_temps(&fn, &map, ir_function)) {
    goto oom;
  }
  if (!mir_run_passes(&fn)) {
    goto oom;
  }

  g_mir_ra_trace_name = ir_function->name;
  mettle_compiler_ctx_set_pass_name("mir_regalloc");
  if (!mir_regalloc(&fn) || fn.has_error) {
    goto oom;
  }
  mir_root_local_addresses(&fn);
  if (!ir_pass_name_is_skipped("mir_thread_dispatch")) {
    mettle_compiler_ctx_set_pass_name("mir_thread_dispatch");
    mir_thread_dispatch(&fn);
    if (fn.has_error) {
      goto oom;
    }
  }
  if (!ir_pass_name_is_skipped("mir_place_blocks")) {
    mettle_compiler_ctx_set_pass_name("mir_place_blocks");
    mir_place_blocks(&fn);
    if (fn.has_error) {
      goto oom;
    }
  }
  if (fn.code_moved_after_allocation && !mir_cfg_refresh_live_positions(&fn)) {
    goto oom;
  }
  mir_maybe_dump_function(&fn, ir_function);
  if (mir_verify_enabled() && !mir_verify_structure(&fn, "mir_regalloc", 1)) {
    goto oom;
  }
  fn.cur_ir_index = -1;
  if (mir_annotate_enabled()) {
    mir_annotate_begin_function(
        ir_function->name, ir_function, mir_function_filename(ir_function),
        (ir_function->location.line));
    mir_annotate_note_backend("register-allocated", NULL);
  }
  mettle_compiler_ctx_set_pass_name("mir_encode");
  if (!mir_encode(&fn) || fn.has_error) {
    mir_annotate_end_function();
    goto oom;
  }
  mir_annotate_end_function();
  mettle_compiler_ctx_set_pass_name(NULL);
  mettle_compiler_ice_set_backend_dump(NULL, NULL);

  if (ir_machine_collecting() && ir_function->name) {
    ir_machine_note_frame(ir_function->name,
                          (long long)context->frame_size,
                          mir_encode_last_spills);
  }
  free(dirty_masks);
  free((void *)wb.dirty_always);
  free(wb.names);
  free(wb.all);
  free(wb.at);
  free((void *)wb.uncached);
  mir_name_map_destroy(&map);
  mir_function_destroy(&fn);
  ir_value_range_oracle_destroy(vr_oracle);
  mir_temp_defs_end();
  mir_struct_homes_end();
  return 1;

oom:
  if (generator->has_user_error) {
    mettle_compiler_ice_set_backend_dump(NULL, NULL);
  } else {
    mettle_compiler_ice_capture_backend();
  }
  if (!generator->has_error) {
    code_generator_set_error(generator,
                             "Out of memory or unsupported construct while "
                             "emitting MIR for function '%s'",
                             ir_function->name ? ir_function->name : "?");
  }
  free(dirty_masks);
  free((void *)wb.dirty_always);
  free(wb.names);
  free(wb.all);
  free(wb.at);
  free((void *)wb.uncached);
  mir_name_map_destroy(&map);
  mir_function_destroy(&fn);
  ir_value_range_oracle_destroy(vr_oracle);
  mir_temp_defs_end();
  mir_struct_homes_end();
  return 0;
}
