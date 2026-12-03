#include "codegen/binary/riscv_mir_sel.h"

#include <stdlib.h>
#include <string.h>

#define RM_REG_ARGS 16

typedef struct {
  int reg[RM_REG_ARGS];
  int value[RM_REG_ARGS];
  int count;
  int freg[RM_REG_ARGS];
  int fvalue[RM_REG_ARGS];
  int fbits[RM_REG_ARGS];
  int fcount;
} RmArgMoves;

void rm_describe(int word, const MtlcType *type, RvArgType *out) {
  int is_unsigned = 0;
  int width;
  out->type = type;
  out->aggregate = rv_type_is_aggregate(type);
  if (out->aggregate) {
    out->size = rv_type_size(type, word);
    out->alignment = rv_type_alignment(type, word);
  } else {
    width = rv_scalar_width(type, word, &is_unsigned);
    out->size = width > word ? width : word;
    out->alignment = out->size;
  }
  if (out->size <= 0) {
    out->size = 1;
  }
}

int rm_abi_canonical(RmSel *s, const MtlcType *type) {
  int is_unsigned = 0;
  int width;
  if (!type || rv_type_is_aggregate(type)) {
    return 1;
  }
  width = rv_scalar_width(type, s->word, &is_unsigned);
  return width >= s->word || width < 4 || !is_unsigned;
}

static int rm_is_named(const IRInstruction *in, const char *name) {
  return in->op == IR_OP_CALL && in->text && strcmp(in->text, name) == 0;
}

static int rm_abi_extend(RmSel *s, int *reg, const MtlcType *type) {
  int is_unsigned = 0;
  int width;
  int out;
  if (!type || rv_type_is_aggregate(type)) {
    return 1;
  }
  width = rv_scalar_width(type, s->word, &is_unsigned);
  if (width >= s->word) {
    return 1;
  }
  out = rm_new(s);
  if (width == 4 && s->p->xlen == 64) {
    is_unsigned = 0;
  }
  if (!rm_e_ext(s, out, *reg, width, is_unsigned)) {
    return 0;
  }
  *reg = out;
  return 1;
}

int rm_arg_address(RmSel *s, const RvCallPlan *plan, int k, int *reg) {
  if (plan->by_address[k]) {
    return rm_use(s, &plan->args[k], reg);
  }
  return rm_operand_address(s, &plan->args[k], reg);
}

static int rm_literal_arg(RmSel *s, const RvCallPlan *plan, int k) {
  return !plan->by_address[k] &&
         rm_literal_fills(s, &plan->args[k], plan->types[k].size);
}

static int rm_load_part(RmSel *s, const RvCallPlan *plan, int k, int high,
                        int *reg) {
  const RvArgType *t = &plan->types[k];
  int w = s->word;
  int addr;
  *reg = rm_new(s);
  if (w == 8 && rm_literal_arg(s, plan, k)) {
    return high ? rm_e_li(s, *reg, (int64_t)ir_operand_string_length(
                                       &plan->args[k]))
                : rm_string(s, &plan->args[k], 1, *reg);
  }
  if (!rm_arg_address(s, plan, k, &addr)) {
    return 0;
  }
  if (high) {
    return rm_load_bytes(s, *reg, addr, w, t->size - w, t->alignment);
  }
  return rm_load_bytes(s, *reg, addr, 0, t->size < w ? t->size : w,
                       t->alignment);
}

int rm_arg_copies_all(RmSel *s, const RvCallPlan *plan, int base) {
  int k;
  for (k = 0; k < plan->count; k++) {
    int known = !plan->by_address[k] &&
                rv_operand_is_aggregate(&s->f, &plan->args[k], NULL);
    int src;
    int dst;
    if (!plan->locs[base + k].by_reference) {
      continue;
    }
    dst = rm_new(s);
    if (rm_literal_arg(s, plan, k)) {
      if (!rm_e_frame(s, dst, s->arg_copy, plan->copy_offset[k]) ||
          !rm_store_literal(s, dst, &plan->args[k])) {
        return 0;
      }
      continue;
    }
    if (!rm_arg_address(s, plan, k, &src) ||
        !rm_e_frame(s, dst, s->arg_copy, plan->copy_offset[k]) ||
        !rm_copy_bytes(s, dst, src, plan->types[k].size,
                       known ? plan->types[k].alignment : 0)) {
      return 0;
    }
  }
  return 1;
}

static int rm_load_arg(RmSel *s, const RvCallPlan *plan, int k,
                       const RiscvArgLocation *loc, int *reg) {
  const RvArgType *t = &plan->types[k];
  if (loc->by_reference) {
    *reg = rm_new(s);
    return rm_e_frame(s, *reg, s->arg_copy, plan->copy_offset[k]);
  }
  if (plan->args[k].kind == IR_OPERAND_STRING && rv_type_is_cstring(t->type)) {
    *reg = rm_new(s);
    return rm_string(s, &plan->args[k], 1, *reg);
  }
  if (t->aggregate && (t->size > s->word || plan->by_address[k])) {
    return rm_load_part(s, plan, k, 0, reg);
  }
  return rm_use(s, &plan->args[k], reg) &&
         (t->aggregate || rm_abi_extend(s, reg, t->type));
}

static int rm_stack_store(RmSel *s, int value, int offset) {
  return rm_e_store(s, s->word == 8 ? RISCV_OP_SD : RISCV_OP_SW, value,
                    RISCV_SP, offset);
}

int rm_arg_dead(RmSel *s, const RvCallPlan *plan, int k) {
  return s->call_name && !plan->lead && !plan->sret &&
         rm_param_dead(s->p, s->call_name, k);
}

static int rm_stack_arg(RmSel *s, const RvCallPlan *plan, int k,
                        const RiscvArgLocation *loc) {
  const RvArgType *t = &plan->types[k];
  int v;
  if (rm_arg_dead(s, plan, k)) {
    return 1;
  }
  if (loc->kind == RISCV_ARG_SPLIT_REGISTER_STACK) {
    return rm_load_part(s, plan, k, 1, &v) &&
           rm_stack_store(s, v, loc->stack_offset);
  }
  if (loc->kind != RISCV_ARG_ON_STACK) {
    return 1;
  }
  if (!rm_load_arg(s, plan, k, loc, &v) ||
      !rm_stack_store(s, v, loc->stack_offset)) {
    return 0;
  }
  if (!loc->by_reference && t->aggregate && t->size > s->word) {
    return rm_load_part(s, plan, k, 1, &v) &&
           rm_stack_store(s, v, loc->stack_offset + s->word);
  }
  return 1;
}

static int rm_stack_args_all(RmSel *s, const RvCallPlan *plan, int base) {
  int k;
  for (k = 0; k < plan->count; k++) {
    if (!rm_stack_arg(s, plan, k, &plan->locs[base + k])) {
      return 0;
    }
  }
  return 1;
}

static int rm_note_move(RmSel *s, RmArgMoves *mv, int reg, int value) {
  if (mv->count >= RM_REG_ARGS || reg < 0) {
    return rm_decline(s, "an argument register is out of range");
  }
  mv->reg[mv->count] = reg;
  mv->value[mv->count] = value;
  mv->count++;
  return 1;
}

static int rm_note_float(RmSel *s, RmArgMoves *mv,
                         const RiscvArgLocation *loc, int value) {
  if (mv->fcount >= RM_REG_ARGS) {
    return rm_decline(s, "an argument register is out of range");
  }
  mv->freg[mv->fcount] = loc->reg;
  mv->fvalue[mv->fcount] = value;
  mv->fbits[mv->fcount] = loc->float_bits;
  mv->fcount++;
  return 1;
}

static int rm_register_args(RmSel *s, const RvCallPlan *plan, int base,
                            RmArgMoves *mv) {
  int k;
  for (k = 0; k < plan->count; k++) {
    const RiscvArgLocation *loc = &plan->locs[base + k];
    int v;
    if (loc->kind == RISCV_ARG_ON_STACK || rm_arg_dead(s, plan, k)) {
      continue;
    }
    if (loc->kind == RISCV_ARG_IN_FLOAT) {
      if (!rm_load_arg(s, plan, k, loc, &v) ||
          !rm_note_float(s, mv, loc, v)) {
        return 0;
      }
      continue;
    }
    if (!rm_load_arg(s, plan, k, loc, &v) ||
        !rm_note_move(s, mv, loc->reg, v)) {
      return 0;
    }
    if (loc->kind == RISCV_ARG_IN_REGISTER_PAIR &&
        (!rm_load_part(s, plan, k, 1, &v) ||
         !rm_note_move(s, mv, loc->reg_high, v))) {
      return 0;
    }
  }
  return 1;
}

static void rm_asm_inline_call(RmSel *s, RmInst *call) {
  const RvFnInfo *callee =
      call->rs1 == RM_NONE && call->sym ? rv_find_fn(s->p, call->sym) : NULL;
  if (!callee || !callee->asm_inline ||
      (!s->m->handler && callee->asm_size > 2 &&
       (callee->asm_sites != 1 || !callee->asm_plain))) {
    return;
  }
  call->flags |= RM_F_ASM;
  call->def_mask = callee->asm_inline_writes;
}

static void rm_handler_noreturn_call(RmSel *s, RmInst *call) {
  const RvFnInfo *callee =
      call->rs1 == RM_NONE && call->sym && !(call->flags & RM_F_ASM)
          ? rv_find_fn(s->p, call->sym)
          : NULL;
  if (!s->m->handler || !callee || !callee->mir_done) {
    return;
  }
  call->def_mask = callee->mir_noreturn
                       ? 0
                       : (callee->mir_writes_real & rm_caller_saved_mask()) |
                             (1u << RISCV_RA);
}

int rm_sel_asm(RmSel *s, const IRInstruction *in) {
  RmInst *call;
  unsigned writes;
  if (!rv_asm_block_writes(s->p, in->text, &writes)) {
    return rm_decline(s, "an asm block whose effects are not known");
  }
  call = rm_push(s->m, RM_CALL);
  if (!call) {
    return rm_ok(s);
  }
  call->use_mask = 0;
  call->def_mask = writes;
  call->rs1 = RM_NONE;
  call->sym = in->text;
  call->flags = RM_F_ASM | RM_F_ASM_BLOCK;
  return 1;
}

int rm_float_transfer(RmSel *s, int to_float, int bits, int freg, int value) {
  RmInst *t = rm_push(s->m, RM_OP);
  if (!t) {
    return rm_ok(s);
  }
  t->op = (unsigned char)(to_float ? (bits == 64 ? RISCV_OP_FMV_D_X
                                                 : RISCV_OP_FMV_W_X)
                                   : (bits == 64 ? RISCV_OP_FMV_X_D
                                                 : RISCV_OP_FMV_X_W));
  t->rd = to_float ? 32 + freg : value;
  t->rs1 = to_float ? value : 32 + freg;
  t->rs2 = RM_NONE;
  t->flags |= RM_F_VOLATILE;
  return 1;
}

int rm_float_pair_transfer(RmSel *s, int to_float, int freg, int lo,
                           int hi) {
  RmInst *t;
  int part;
  if (to_float) {
    t = rm_push(s->m, RM_OP);
    if (!t) {
      return rm_ok(s);
    }
    t->op = (unsigned char)RISCV_OP_FMV_D_X;
    t->rd = 32 + freg;
    t->rs1 = lo;
    t->rs2 = hi;
    t->flags |= RM_F_VOLATILE;
    return 1;
  }
  for (part = 0; part < 2; part++) {
    t = rm_push(s->m, RM_OP);
    if (!t) {
      return rm_ok(s);
    }
    t->op = (unsigned char)RISCV_OP_FMV_X_D;
    t->rd = part ? hi : lo;
    t->rs1 = 32 + freg;
    t->rs2 = RM_NONE;
    t->imm = part;
    t->flags |= RM_F_VOLATILE;
  }
  return 1;
}

static int rm_emit_call(RmSel *s, const IRInstruction *in,
                        const RmArgMoves *mv, int target) {
  RmInst *call;
  uint32_t uses = 0;
  uint32_t fuses = 0;
  int i;
  for (i = 0; i < mv->fcount; i++) {
    if (!rm_float_transfer(s, 1, mv->fbits[i], mv->freg[i], mv->fvalue[i])) {
      return 0;
    }
    fuses |= 1u << mv->freg[i];
  }
  for (i = 0; i < mv->count; i++) {
    if (!rm_e_mv(s, mv->reg[i], mv->value[i])) {
      return 0;
    }
    uses |= 1u << mv->reg[i];
  }
  call = rm_push(s->m, RM_CALL);
  if (!call) {
    return rm_ok(s);
  }
  call->use_mask = uses;
  call->fmask = fuses;
  call->def_mask = target == RM_NONE && in->op == IR_OP_CALL
                       ? rm_call_clobbers(s->p, in->text)
                       : rm_caller_saved_mask() | (1u << RISCV_RA);
  call->rs1 = target;
  call->sym = in->op == IR_OP_CALL ? in->text : NULL;
  rm_asm_inline_call(s, call);
  rm_handler_noreturn_call(s, call);
  return 1;
}

int rm_emit_call_regs(RmSel *s, const IRInstruction *in, const int *regs,
                      const int *values, int count, int target) {
  RmArgMoves mv;
  int i;
  mv.count = 0;
  mv.fcount = 0;
  for (i = 0; i < count; i++) {
    if (!rm_note_move(s, &mv, regs[i], values[i])) {
      return 0;
    }
  }
  return rm_emit_call(s, in, &mv, target);
}

int rm_routine_call(RmSel *s, const char *name, const int *regs,
                    const int *values, int count) {
  RmInst *call;
  uint32_t uses = 0;
  int i;
  for (i = 0; i < count; i++) {
    if (!rm_e_mv(s, regs[i], values[i])) {
      return 0;
    }
    uses |= 1u << regs[i];
  }
  call = rm_push(s->m, RM_CALL);
  if (!call) {
    return rm_ok(s);
  }
  call->use_mask = uses;
  call->def_mask = rm_caller_saved_mask() | (1u << RISCV_RA);
  call->sym = name;
  call->flags = RM_F_ROUTINE;
  return 1;
}

int rm_call_target(RmSel *s, const IRInstruction *in, int *target) {
  const IRModuleSymbol *symbol;
  const char *name;
  RvFnInfo *info;
  *target = RM_NONE;
  if (in->op == IR_OP_CALL_INDIRECT) {
    return rm_use(s, &in->lhs, target);
  }
  if (!in->text) {
    return rm_decline(s, "a call has no callee");
  }
  info = rv_find_fn(s->p, in->text);
  if (info && info->label >= 0) {
    return 1;
  }
  symbol = rv_module_function(s->p, in->text);
  name = symbol ? rv_link_name(symbol) : in->text;
  if (strncmp(name, "mettle_bare_absent_", 19) == 0 ||
      strncmp(name, "mettle_linux_absent_", 20) == 0) {
    return rm_decline(s, "'%s' does not exist on this target", name);
  }
  if (rv_hosted_module(s->f.fn, symbol, name)) {
    return rm_decline(s, "'%s' needs an operating system", name);
  }
  if (strncmp(name, "mettle_board_", 13) == 0) {
    return rm_decline(s, "'%s' is provided by a board", name);
  }
  return 1;
}

int rm_result_regs(RmSel *s, int *lo, int *hi) {
  *lo = rm_new(s);
  *hi = rm_new(s);
  return rm_e_mv(s, *lo, RISCV_A0) && rm_e_mv(s, *hi, RISCV_A1);
}

int rm_take_lead(RmSel *s, const IRInstruction *in,
                        const RvCallPlan *plan, int lo, int hi) {
  const RvArgType *r = &plan->result;
  int w = s->word;
  int p;
  if (!rm_use(s, &in->arguments[0], &p)) {
    return 0;
  }
  if (!plan->sret &&
      (!rm_store_bytes(s, lo, p, 0, r->size < w ? r->size : w, r->alignment) ||
       (r->size > w &&
        !rm_store_bytes(s, hi, p, w, r->size - w, r->alignment)))) {
    return 0;
  }
  return rm_store_dest(s, &in->dest, p);
}

static int rm_take_result(RmSel *s, const IRInstruction *in,
                          const RvCallPlan *plan, int buffer) {
  const RvArgType *r = &plan->result;
  int w = s->word;
  int lo;
  int hi;
  int addr;
  if (plan->lead && r->size > w) {
    return rm_result_regs(s, &lo, &hi) && rm_take_lead(s, in, plan, lo, hi);
  }
  if (in->dest.kind == IR_OPERAND_NONE || r->size == 0) {
    return 1;
  }
  if (plan->fresult) {
    lo = rm_new(s);
    return rm_float_transfer(s, 0, plan->fresult, 10, lo) &&
           rm_store_dest(s, &in->dest, lo);
  }
  if (!rm_result_regs(s, &lo, &hi)) {
    return 0;
  }
  if (!r->aggregate) {
    int c = rm_new(s);
    if (rm_abi_canonical(s, r->type)) {
      return rm_e_arrives(s, c, lo, r->type) &&
             rm_store_dest(s, &in->dest, c);
    }
    return rm_canon_type(s, c, lo, r->type) && rm_store_dest(s, &in->dest, c);
  }
  if (r->size <= w) {
    return rm_store_dest(s, &in->dest, lo);
  }
  addr = rm_new(s);
  if (!plan->sret &&
      (!rm_e_store_obj(s, w == 8 ? RISCV_OP_SD : RISCV_OP_SW, lo, buffer, 0) ||
       !rm_e_store_obj(s, w == 8 ? RISCV_OP_SD : RISCV_OP_SW, hi, buffer, w))) {
    return 0;
  }
  return rm_e_frame(s, addr, buffer, 0) && rm_store_dest(s, &in->dest, addr);
}

static int rm_result_pointer(RmSel *s, const IRInstruction *in,
                             const RvCallPlan *plan, int buffer,
                             RmArgMoves *mv) {
  int v;
  if (!plan->sret) {
    return 1;
  }
  if (plan->lead) {
    return rm_use(s, &in->arguments[0], &v) &&
           rm_note_move(s, mv, RISCV_A0, v);
  }
  v = rm_new(s);
  return rm_e_frame(s, v, buffer, 0) && rm_note_move(s, mv, RISCV_A0, v);
}

int rm_call_buffer(RmSel *s, const IRInstruction *in, int *buffer) {
  int stack = 0;
  int copy = 0;
  int size = 0;
  *buffer = RM_NONE;
  if (!rv_call_stack_bytes(&s->f, in, &stack, &copy, &size)) {
    return rm_ok(s);
  }
  if (stack > s->m->outgoing) {
    s->m->outgoing = stack;
  }
  if (size > 0) {
    *buffer = rm_object(s->m, size, 16, RM_OBJ_LOCAL);
  }
  return 1;
}

static int rm_zeroes_known_span(const IRInstruction *in) {
  return rm_is_named(in, "memset") &&
         in->arguments[1].kind == IR_OPERAND_INT &&
         in->arguments[1].int_value == 0 &&
         in->arguments[2].kind == IR_OPERAND_INT;
}

static int rm_keep_push(RmSel *s, const char *sym, int value, int slot) {
  RmInst *c = rm_push(s->m, RM_CALL);
  if (!c) {
    return rm_ok(s);
  }
  c->sym = sym;
  c->flags = RM_F_ROUTINE;
  c->rs2 = value;
  c->imm = slot;
  return 1;
}

static int rm_keep_builtin(RmSel *s, const IRInstruction *in,
                           const char *stub) {
  int values[RV_KEEP_ARGS];
  int k;
  for (k = 0; k < RV_KEEP_ARGS; k++) {
    if (!rm_use(s, &in->arguments[k], &values[k])) {
      return 0;
    }
  }
  if (!rm_keep_push(s, RV_KEEP_BEGIN, RM_NONE, 0)) {
    return 0;
  }
  for (k = 0; k < RV_KEEP_ARGS; k++) {
    if (!rm_keep_push(s, RV_KEEP_ARG, values[k], k)) {
      return 0;
    }
  }
  return rm_keep_push(s, stub, RM_NONE, 0);
}

static int rm_memory_builtin(RmSel *s, const IRInstruction *in) {
  static const int regs[3] = {RISCV_A0, RISCV_A1, RISCV_A2};
  const char *routine = RV_MOVE_NAME;
  int values[3];
  int p;
  if (rm_zeroes_known_span(in)) {
    return rm_zero_fill(s, in);
  }
  if (in->cold_path && in->dest.kind == IR_OPERAND_NONE && !rm_e() &&
      (rm_is_named(in, "memset") || rm_is_named(in, "memcpy"))) {
    return rm_keep_builtin(s, in,
                           rm_is_named(in, "memset") ? RV_KEEP_FILL_NAME
                                                     : RV_KEEP_COPY_NAME);
  }
  if (rm_is_named(in, "memset")) {
    routine = RV_FILL_NAME;
  } else if (rm_is_named(in, "memcpy")) {
    routine = RV_COPY_NAME;
  }
  return rm_use(s, &in->arguments[0], &values[0]) &&
         rm_use(s, &in->arguments[1], &values[1]) &&
         rm_use(s, &in->arguments[2], &values[2]) &&
         rm_routine_call(s, routine, regs, values, 3) &&
         rm_use(s, &in->arguments[0], &p) && rm_store_dest(s, &in->dest, p);
}

int rm_builtin_call(RmSel *s, const IRInstruction *in) {
  RmInst *trap;
  if (rv_hard_float(in)) {
    return rm_hard_float_sel(s, in);
  }
  if (rm_is_named(in, "mettle_crash_trap") ||
      rm_is_named(in, "mettle_crash_trap_ex")) {
    trap = rm_push(s->m, RM_OP);
    if (!trap) {
      return rm_ok(s);
    }
    trap->op = RISCV_OP_EBREAK;
    trap->imm = riscv_image_check_trap() ? 3 : 0;
    return 1;
  }
  if (rv_is_check_routine(in->text)) {
    trap = rm_push(s->m, RM_OP);
    if (!trap) {
      return rm_ok(s);
    }
    trap->op = RISCV_OP_EBREAK;
    trap->sym = rv_check_label(s->p, in->text) >= 0 ? in->text : NULL;
    if (riscv_image_check_trap()) {
      trap->imm = strcmp(in->text, RV_CHECK_NULL) == 0     ? 1
                  : strcmp(in->text, RV_CHECK_BOUNDS) == 0 ? 2
                                                           : 5;
    }
    return 1;
  }
  if (rm_is_named(in, IR_SYSCALL_CALL_NAME)) {
    return rm_decline(s, "system calls need an operating system");
  }
  return rm_memory_builtin(s, in);
}

static int rm_call_body(RmSel *s, const IRInstruction *in, RvCallPlan *plan) {
  RmArgMoves mv;
  int base = plan->sret ? 1 : 0;
  int buffer;
  int target;
  mv.count = 0;
  mv.fcount = 0;
  return rm_call_buffer(s, in, &buffer) && rm_arg_copies_all(s, plan, base) &&
         rm_call_target(s, in, &target) && rm_stack_args_all(s, plan, base) &&
         rm_register_args(s, plan, base, &mv) &&
         rm_result_pointer(s, in, plan, buffer, &mv) &&
         rm_emit_call(s, in, &mv, target) &&
         rm_take_result(s, in, plan, buffer);
}

int rm_sel_call(RmSel *s, const IRInstruction *in, size_t index) {
  RvCallPlan *plan;
  int ok;
  (void)index;
  if (rv_is_builtin_call(s->p, in)) {
    return rm_builtin_call(s, in);
  }
  plan = malloc(sizeof(*plan));
  if (!plan) {
    return rm_decline(s, "out of memory planning a call");
  }
  s->call_name = in->op == IR_OP_CALL ? in->text : NULL;
  ok = rv_call_plan(&s->f, in, plan) ? rm_call_body(s, in, plan) : rm_ok(s);
  s->call_name = NULL;
  free(plan);
  return ok;
}

static int rm_return_aggregate(RmSel *s, const IRInstruction *in,
                               const MtlcType *t, uint32_t *mask) {
  int w = s->word;
  int size = rv_type_size(t, w);
  int addr;
  int lo = rm_new(s);
  int hi = rm_new(s);
  if (!rm_operand_address(s, &in->lhs, &addr)) {
    return 0;
  }
  if (s->sret != RM_NONE) {
    *mask = 1u << RISCV_A0;
    return rm_copy_bytes(s, s->sret, addr, size,
                         rv_operand_is_aggregate(&s->f, &in->lhs, NULL)
                             ? rv_type_alignment(t, w)
                             : 0) &&
           rm_e_mv(s, RISCV_A0, s->sret);
  }
  *mask = (1u << RISCV_A0) | (1u << RISCV_A1);
  return rm_load_bytes(s, lo, addr, 0, w, rv_type_alignment(t, w)) &&
         rm_load_bytes(s, hi, addr, w, size - w, rv_type_alignment(t, w)) &&
         rm_e_mv(s, RISCV_A0, lo) && rm_e_mv(s, RISCV_A1, hi);
}

static int rm_return_value(RmSel *s, const IRInstruction *in,
                           uint32_t *mask) {
  const MtlcType *t = s->f.return_type;
  int bits = rv_freg_result(s->p, s->f.fn->name);
  int v;
  int c;
  if (bits) {
    *mask = 0;
    return rm_use(s, &in->lhs, &v) && rm_float_transfer(s, 1, bits, 10, v);
  }
  *mask = 1u << RISCV_A0;
  if (!rv_type_is_aggregate(t)) {
    c = rm_new(s);
    return rm_use(s, &in->lhs, &v) && rm_canon_type(s, c, v, t) &&
           rm_abi_extend(s, &c, t) && rm_e_mv(s, RISCV_A0, c);
  }
  if (s->sret != RM_NONE || rv_type_size(t, s->word) > s->word) {
    return rm_return_aggregate(s, in, t, mask);
  }
  return rm_use(s, &in->lhs, &v) && rm_e_mv(s, RISCV_A0, v);
}

int rm_sel_return(RmSel *s, const IRInstruction *in) {
  uint32_t mask = 0;
  RmInst *ret;
  if (in->lhs.kind != IR_OPERAND_NONE && !rm_result_dead(s->p, s->info) &&
      !rm_return_value(s, in, &mask)) {
    return 0;
  }
  ret = rm_push(s->m, RM_RET);
  if (!ret) {
    return rm_ok(s);
  }
  ret->use_mask = mask;
  if (in->lhs.kind != IR_OPERAND_NONE && !rm_result_dead(s->p, s->info) &&
      rv_freg_result(s->p, s->f.fn->name)) {
    ret->fmask = 1u << 10;
  }
  return 1;
}
