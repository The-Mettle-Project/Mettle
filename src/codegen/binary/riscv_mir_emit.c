#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_mir_objective.h"
#include "codegen/binary/riscv_mir_opt.h"
#include "codegen/binary/riscv_mir_prog.h"

#include <stdlib.h>
#include <string.h>

#define RM_SCRATCH_SYMBOL ".Lrv.mir.scratch"

typedef struct {
  RvProgram *p;
  RvFnInfo *info;
  const RmFunc *m;
  const RmFrame *fr;
  RiscvEmit *e;
  int scratch;
  int *labels;
  int outside;
  int epilogue;
  int last_ret;
  int shared;
  int paired;
  int extra;
  int vexit;
  RmWrap wrap;
} RmOut;

static int rm_reg(const RmOut *o, int reg) {
  if (reg < 0) {
    return RISCV_ZERO;
  }
  return rm_is_vreg(reg) ? o->m->color[reg - RM_VREG0] : reg;
}

static int64_t rm_obj_offset(const RmOut *o, const RmInst *in) {
  return (int64_t)o->m->objs[in->obj].offset + in->imm + o->extra;
}

static int rm_out_freg(const RmOut *o, const RmInst *in, unsigned field,
                       int reg) {
  if (riscv_op_freg((RiscvOp)in->op, field)) {
    return reg >= 32 && reg < 64 ? reg - 32 : -1;
  }
  return rm_reg(o, reg);
}

static int rm_out_float(RmOut *o, const RmInst *in) {
  RiscvInst x;
  RiscvFormat format = riscv_op_info((RiscvOp)in->op)->format;
  memset(&x, 0, sizeof(x));
  x.op = (RiscvOp)in->op;
  x.rd = rm_out_freg(o, in, RISCV_F_RD, in->rd);
  x.rs1 = rm_out_freg(o, in, RISCV_F_RS1, in->rs1);
  x.rs2 = rm_out_freg(o, in, RISCV_F_RS2, in->rs2);
  if (format == RISCV_FMT_FR || format == RISCV_FMT_FUNARY) {
    x.csr = (int)in->imm;
  }
  if (format == RISCV_FMT_FLOAD || format == RISCV_FMT_FSTORE) {
    x.imm = in->obj >= 0 ? rm_obj_offset(o, in) : in->imm;
    x.rs1 = in->obj >= 0 ? RISCV_SP : x.rs1;
    if (format == RISCV_FMT_FLOAD) {
      return riscv_emit_load(o->e, x.op, x.rd, x.rs1, x.imm);
    }
    return riscv_emit_store(o->e, x.op, x.rs2, x.rs1, x.imm);
  }
  if (format == RISCV_FMT_FUNARY || format == RISCV_FMT_FUNARYN) {
    x.rs2 = 0;
  }
  return riscv_emit(o->e, &x);
}

static int rm_out_op(RmOut *o, const RmInst *in) {
  RiscvOp op = (RiscvOp)in->op;
  if (riscv_op_is_float(op)) {
    return rm_out_float(o, in);
  }
  switch (riscv_op_info(op)->format) {
  case RISCV_FMT_R:
    return riscv_emit_r(o->e, op, rm_reg(o, in->rd), rm_reg(o, in->rs1),
                        rm_reg(o, in->rs2));
  case RISCV_FMT_LOAD:
    if (in->obj >= 0) {
      return riscv_emit_load(o->e, op, rm_reg(o, in->rd), RISCV_SP,
                             rm_obj_offset(o, in));
    }
    return riscv_emit_load(o->e, op, rm_reg(o, in->rd), rm_reg(o, in->rs1),
                           in->imm);
  case RISCV_FMT_S:
    if (in->obj >= 0) {
      return riscv_emit_store(o->e, op, rm_reg(o, in->rs2), RISCV_SP,
                              rm_obj_offset(o, in));
    }
    return riscv_emit_store(o->e, op, rm_reg(o, in->rs2), rm_reg(o, in->rs1),
                            in->imm);
  case RISCV_FMT_FIXED:
    if (op == RISCV_OP_EBREAK && in->sym) {
      return rv_check_jump(o->e, o->scratch ? o->outside
                                            : rv_check_label(o->p, in->sym));
    }
    if (op == RISCV_OP_EBREAK && in->imm && riscv_image_check_trap() &&
        !riscv_emit_load_imm(o->e, RISCV_T1, in->imm)) {
      return 0;
    }
    return riscv_emit_fixed(o->e, op);
  case RISCV_FMT_U:
    return riscv_emit_u(o->e, op, rm_reg(o, in->rd), in->imm);
  default:
    if (op == RISCV_OP_ADDI && in->rd == RISCV_SP && in->rs1 == RISCV_SP) {
      return riscv_emit_add_imm(o->e, RISCV_SP, RISCV_SP, in->imm);
    }
    return riscv_emit_i(o->e, op, rm_reg(o, in->rd), rm_reg(o, in->rs1),
                        in->imm);
  }
}

static RiscvOp rm_ext_op(const RmOut *o, const RmInst *in) {
  RiscvExtSet ext = riscv_emit_extensions(o->e);
  int is_unsigned = (in->flags & RM_F_UNSIGNED) != 0;
  if ((ext & RISCV_EXT_ZBB) && in->width == 1 && !is_unsigned) {
    return RISCV_OP_SEXT_B;
  }
  if ((ext & RISCV_EXT_ZBB) && in->width == 2) {
    return is_unsigned ? RISCV_OP_ZEXT_H : RISCV_OP_SEXT_H;
  }
  if ((ext & RISCV_EXT_ZBA) && in->width == 4 && is_unsigned &&
      o->p->xlen == 64) {
    return RISCV_OP_ADD_UW;
  }
  if ((ext & RISCV_EXT_ZBKB) && is_unsigned &&
      in->width * 16 == o->p->xlen) {
    return RISCV_OP_PACK;
  }
  if ((ext & RISCV_EXT_ZBKB) && is_unsigned && in->width == 2) {
    return RISCV_OP_PACKW;
  }
  return RISCV_OP_INVALID;
}

static int rm_out_ext(RmOut *o, const RmInst *in) {
  int rd = rm_reg(o, in->rd);
  int rs = rm_reg(o, in->rs1);
  int is_unsigned = (in->flags & RM_F_UNSIGNED) != 0;
  int xlen = o->p->xlen;
  int shift = xlen - in->width * 8;
  RiscvOp op = rm_ext_op(o, in);
  if (in->width >= o->p->word) {
    return rd == rs || riscv_emit_i(o->e, RISCV_OP_ADDI, rd, rs, 0);
  }
  if (op == RISCV_OP_ADD_UW || op == RISCV_OP_PACK || op == RISCV_OP_PACKW) {
    return riscv_emit_r(o->e, op, rd, rs, RISCV_ZERO);
  }
  if (op != RISCV_OP_INVALID) {
    return riscv_emit_i(o->e, op, rd, rs, 0);
  }
  if (in->width == 4 && !is_unsigned) {
    return riscv_emit_i(o->e, RISCV_OP_ADDIW, rd, rs, 0);
  }
  if (in->width == 1 && is_unsigned) {
    return riscv_emit_i(o->e, RISCV_OP_ANDI, rd, rs, 255);
  }
  return riscv_emit_i(o->e, RISCV_OP_SLLI, rd, rs, shift) &&
         riscv_emit_i(o->e, is_unsigned ? RISCV_OP_SRLI : RISCV_OP_SRAI, rd,
                      rd, shift);
}

static const char *rm_function_symbol(const RmOut *o, const char *name) {
  const IRModuleSymbol *symbol = ir_program_lookup_symbol(o->p->prog, name);
  return symbol ? rv_link_name(symbol) : name;
}

static int rm_out_func(RmOut *o, const RmInst *in) {
  RvFnInfo *info = rv_find_fn(o->p, in->sym);
  int rd = rm_reg(o, in->rd);
  if (info && info->label >= 0) {
    return riscv_emit_label_address(o->e, rd,
                                    o->scratch ? o->outside : info->label);
  }
  return riscv_emit_symbol_address(o->e, rd, rm_function_symbol(o, in->sym),
                                   0);
}

static int rm_out_string(RmOut *o, const RmInst *in) {
  RvFunc f;
  if (o->scratch) {
    return riscv_emit_symbol_address(o->e, rm_reg(o, in->rd),
                                     RM_SCRATCH_SYMBOL, 0);
  }
  memset(&f, 0, sizeof(f));
  f.p = o->p;
  f.e = o->e;
  f.fn = o->info->fn;
  return rv_string_literal(&f, in->str, (in->flags & RM_F_CHARS) != 0,
                           rm_reg(o, in->rd));
}

static int rm_out_symbol(RmOut *o, const RmInst *in, int rd) {
  unsigned char bytes[2048];
  size_t used = 0;
  size_t offset = 0;
  int align = 1;
  if (o->scratch && strncmp(in->sym, ".Lrv.crc.", 9) == 0) {
    return riscv_emit_symbol_address(o->e, rd, RM_SCRATCH_SYMBOL, 0);
  }
  if (strncmp(in->sym, ".Lrv.crc.", 9) == 0 &&
      !binary_emitter_find_symbol(o->p->emitter, in->sym)) {
    if (!rm_crc_table_bytes(in->sym, bytes, sizeof(bytes), &used, &align) ||
        !binary_emitter_align_section(o->p->emitter, o->p->rodata,
                                      (size_t)align, 0) ||
        !binary_emitter_append_bytes(o->p->emitter, o->p->rodata, bytes, used,
                                     &offset) ||
        !binary_emitter_define_symbol(o->p->emitter, in->sym,
                                      BINARY_SYMBOL_LOCAL, o->p->rodata,
                                      offset, used)) {
      return 0;
    }
  }
  return riscv_emit_symbol_address(o->e, rd, in->sym, in->imm);
}

static int rm_routine_label(RvProgram *p, RvRoutine *r) {
  if (r->label < 0) {
    r->label = riscv_new_label(p->e);
  }
  r->used = 1;
  return r->label;
}

static int rm_out_routine(RmOut *o, const RmInst *in) {
  int label;
  if (o->scratch) {
    return riscv_emit_call(o->e, o->outside);
  }
  if (rv_soft_routine(o->p, in->sym)) {
    label = rm_routine_label(o->p, rv_soft_routine(o->p, in->sym));
  } else if (rv_block_routine(o->p, in->sym)) {
    label = rm_routine_label(o->p, rv_block_routine(o->p, in->sym));
  } else {
    label = rm_routine_label(o->p, &o->p->udiv);
    if (strcmp(in->sym, RV_SDIV_NAME) == 0) {
      label = rm_routine_label(o->p, &o->p->sdiv);
    }
  }
  return label >= 0 && riscv_emit_call(o->e, label);
}

static int rm_out_list(RmOut *o, const RmInst *code, int n);

static int rm_out_tail(RmOut *o, const RmInst *in) {
  RmInst epi[80];
  RvFnInfo *info;
  const IRModuleSymbol *symbol;
  int n = rm_epilogue(o->fr, o->p->word, epi);
  if (epi[n - 1].op == RISCV_OP_CM_POPRET) {
    epi[n - 1].op = RISCV_OP_CM_POP;
  } else {
    n--;
  }
  if (!rm_out_list(o, epi, n)) {
    return 0;
  }
  if (in->rs1 != RM_NONE) {
    return riscv_emit_i(o->e, RISCV_OP_JALR, RISCV_ZERO, rm_reg(o, in->rs1), 0);
  }
  info = rv_find_fn(o->p, in->sym);
  if (info && info->label >= 0) {
    return riscv_emit_jump(o->e, o->scratch ? o->outside : info->label);
  }
  symbol = rv_module_function(o->p, in->sym);
  return riscv_emit_symbol_jump(o->e, RISCV_ZERO,
                                rm_e() ? RISCV_T1 : RISCV_T6,
                                symbol ? rv_link_name(symbol) : in->sym);
}

static int rm_out_asm(RmOut *o, const RmInst *in) {
  RvFnInfo *info;
  if (in->flags & RM_F_ASM_BLOCK) {
    return rv_assemble_text(o->p, o->e, in->sym, o->info->fn->name);
  }
  info = rv_find_fn(o->p, in->sym);
  if (!info || !info->asm_inline) {
    riscv_fail(o->e, "'%s' has no inline body", in->sym);
    return 0;
  }
  return rv_assemble_text(o->p, o->e, info->asm_inline, in->sym);
}

static int rm_out_asm_renamed(RmOut *o, const RmInst *in) {
  size_t from = o->e->item_count;
  if (!rm_out_asm(o, in)) {
    return 0;
  }
  if (in->imm && !rm_rename_emitted(o->e, from, in->imm)) {
    riscv_fail(o->e, "an inline asm body names a float register");
    return 0;
  }
  return 1;
}

static int rm_out_keep(RmOut *o, const RmInst *in) {
  int area = rv_keep_area(o->p->word);
  int label;
  switch (rm_keep_part(in)) {
  case RM_KEEP_BEGIN:
    o->extra += area;
    return riscv_emit_add_imm(o->e, RISCV_SP, RISCV_SP, -area);
  case RM_KEEP_ARG:
    return riscv_emit_store(o->e, o->p->word == 8 ? RISCV_OP_SD : RISCV_OP_SW,
                            rm_reg(o, in->rs2), RISCV_SP,
                            in->imm * o->p->word);
  default:
    label = o->scratch
                ? o->outside
                : rm_routine_label(o->p, rv_block_routine(o->p, in->sym));
    o->extra -= area;
    return label >= 0 && riscv_emit_link_call(o->e, RISCV_T6, label) &&
           riscv_emit_add_imm(o->e, RISCV_SP, RISCV_SP, area);
  }
}

static int rm_out_call(RmOut *o, const RmInst *in) {
  RvFnInfo *info;
  const IRModuleSymbol *symbol;
  if (rm_keep_part(in)) {
    return rm_out_keep(o, in);
  }
  if (in->flags & RM_F_ASM) {
    return rm_out_asm_renamed(o, in);
  }
  if (in->flags & RM_F_TAIL) {
    return rm_out_tail(o, in);
  }
  if (in->flags & RM_F_INX) {
    return rv_hard_float_named(in->sym) &&
           rv_hard_float_pair_emit(o->e, rv_hard_float_named(in->sym));
  }
  if (in->flags & RM_F_ROUTINE) {
    return rm_out_routine(o, in);
  }
  if (in->rs1 != RM_NONE) {
    return riscv_emit_i(o->e, RISCV_OP_JALR, RISCV_RA, rm_reg(o, in->rs1), 0);
  }
  info = rv_find_fn(o->p, in->sym);
  if (info && info->label >= 0) {
    return riscv_emit_call(o->e, o->scratch ? o->outside : info->label);
  }
  if (riscv_vector_call(in->sym)) {
    return riscv_vector_call_emit(o->e, o->p->xlen, in->sym);
  }
  symbol = rv_module_function(o->p, in->sym);
  return riscv_emit_symbol_call(o->e, symbol ? rv_link_name(symbol) : in->sym);
}

static int rm_out_marker(RmOut *o, const RmInst *in) {
  int label = o->scratch ? o->outside
                         : rm_shared_label(o->p, in->kind == RM_JUMP, in->obj);
  if (label < 0) {
    riscv_fail(o->e, "no shared save routine for %d registers", in->obj);
    return 0;
  }
  return in->kind == RM_JUMP ? riscv_emit_jump(o->e, label)
                             : riscv_emit_call(o->e, label);
}

static int rm_out_list(RmOut *o, const RmInst *code, int n) {
  int i;
  for (i = 0; i < n; i++) {
    int ok = code[i].kind == RM_OP && code[i].op == RISCV_OP_MRET &&
                     o->vexit >= 0
                 ? riscv_emit_jump(o->e, o->vexit)
             : code[i].kind == RM_OP ? rm_out_op(o, &code[i])
                                     : rm_out_marker(o, &code[i]);
    if (!ok) {
      return 0;
    }
  }
  return 1;
}

static int rm_out_ret(RmOut *o, int at) {
  RmInst epi[80];
  int n;
  if (at == o->wrap.bare_ret) {
    return riscv_emit_i(o->e, RISCV_OP_JALR, RISCV_ZERO, RISCV_RA, 0);
  }
  if (o->shared && at != o->last_ret) {
    return riscv_emit_jump(o->e, o->epilogue);
  }
  n = rm_epilogue(o->fr, o->p->word, epi);
  return (!o->shared || riscv_bind_label(o->e, o->epilogue)) &&
         rm_out_list(o, epi, n);
}

static int rm_vanishes(const RmOut *o, const RmInst *in) {
  return in->kind == RM_MV && rm_reg(o, in->rd) == rm_reg(o, in->rs1);
}

static int rm_falls_to(const RmOut *o, int at, int label) {
  int i;
  for (i = at + 1; i < o->m->count; i++) {
    const RmInst *in = &o->m->code[i];
    if (in->kind == RM_LABEL && in->obj == label) {
      return 1;
    }
    if (in->kind != RM_LABEL && !rm_vanishes(o, in)) {
      return 0;
    }
  }
  return 0;
}

static int rm_out_flow(RmOut *o, const RmInst *in, int at) {
  if (in->kind == RM_BRANCH && (in->flags & RM_F_TABLE)) {
    return rm_emit_table_branch(o->e, o->labels, rm_reg(o, in->rs1), in);
  }
  if ((in->kind == RM_JUMP || in->kind == RM_BRANCH) &&
      rm_falls_to(o, at, in->obj)) {
    return 1;
  }
  if (!o->scratch && o->e == o->p->e &&
      !rm_profile_note_flow(o->p, o->info, in, o->e->item_count)) {
    return 0;
  }
  switch (in->kind) {
  case RM_CALL:
    return rm_out_call(o, in);
  case RM_RET:
    return rm_out_ret(o, at);
  case RM_LABEL:
    return riscv_bind_label(o->e, o->labels[in->obj]);
  case RM_JUMP:
    return riscv_emit_jump(o->e, o->labels[in->obj]);
  case RM_BRANCH:
    return riscv_emit_branch(o->e, (RiscvOp)in->op, rm_reg(o, in->rs1),
                             rm_reg(o, in->rs2), o->labels[in->obj]);
  default:
    return 1;
  }
}

static int rm_pair_sreg(int reg) {
  return reg == RISCV_S0 || reg == RISCV_S1 ||
         (reg >= RISCV_S2 && reg <= RISCV_S7);
}

static RiscvOp rm_move_pair(const RmOut *o, int at, int *first, int *second) {
  const RmInst *a = &o->m->code[at];
  const RmInst *b;
  int ad;
  int as;
  int bd;
  int bs;
  if (!(riscv_emit_extensions(o->e) & RISCV_EXT_ZCMP) ||
      at + 1 >= o->m->count || at + 1 == o->wrap.prologue_at ||
      (!o->scratch && rm_site_at(o->p, o->info, at + 1))) {
    return RISCV_OP_INVALID;
  }
  b = &o->m->code[at + 1];
  if (a->kind != RM_MV || b->kind != RM_MV) {
    return RISCV_OP_INVALID;
  }
  ad = rm_reg(o, a->rd);
  as = rm_reg(o, a->rs1);
  bd = rm_reg(o, b->rd);
  bs = rm_reg(o, b->rs1);
  if (as == RISCV_A0 && bs == RISCV_A1 && rm_pair_sreg(ad) &&
      rm_pair_sreg(bd) && ad != bd) {
    *first = ad;
    *second = bd;
    return RISCV_OP_CM_MVSA01;
  }
  if (ad == RISCV_A0 && bd == RISCV_A1 && rm_pair_sreg(as) &&
      rm_pair_sreg(bs)) {
    *first = as;
    *second = bs;
    return RISCV_OP_CM_MVA01S;
  }
  return RISCV_OP_INVALID;
}

static int rm_out_move(RmOut *o, const RmInst *in, int at) {
  int rd = rm_reg(o, in->rd);
  int first;
  int second;
  RiscvOp pair;
  if (at > 0 && o->paired == at) {
    return 1;
  }
  if (in->rd >= 32 && in->rd < 64) {
    return in->rd == in->rs1 ||
           riscv_emit_r(o->e,
                        riscv_emit_extensions(o->e) & RISCV_EXT_D
                            ? RISCV_OP_FSGNJ_D
                            : RISCV_OP_FSGNJ_S,
                        in->rd - 32, in->rs1 - 32, in->rs1 - 32);
  }
  pair = rm_move_pair(o, at, &first, &second);
  if (pair != RISCV_OP_INVALID) {
    o->paired = at + 1;
    return riscv_emit_r(o->e, pair, RISCV_ZERO, first, second);
  }
  return rd == rm_reg(o, in->rs1) ||
         riscv_emit_i(o->e, RISCV_OP_ADDI, rd, rm_reg(o, in->rs1), 0);
}

static int rm_out_line(RmOut *o, const SourceLocation *src) {
  return o->scratch || !src ||
         riscv_emit_note_line(o->e, src->filename, src->line, src->column);
}

static int rm_out_inst(RmOut *o, const RmInst *in, int at) {
  int rd = rm_reg(o, in->rd);
  if (!rm_out_line(o, in->src)) {
    return 0;
  }
  switch (in->kind) {
  case RM_OP:
    return rm_out_op(o, in);
  case RM_LI:
    return rm_emit_constant(o->p, o->e, o->scratch, rd, in);
  case RM_MV:
    return rm_out_move(o, in, at);
  case RM_EXT:
    return rm_out_ext(o, in);
  case RM_SYM:
    return rm_out_symbol(o, in, rd);
  case RM_FUNC:
    return rm_out_func(o, in);
  case RM_TABLE:
    return riscv_emit_label_address(o->e, rd, o->labels[in->obj]);
  case RM_STR:
    return rm_out_string(o, in);
  case RM_FRAME:
    return riscv_emit_add_imm(o->e, rd, RISCV_SP, rm_obj_offset(o, in));
  case RM_LOAD_SYM:
    return riscv_emit_symbol_load(o->e, (RiscvOp)in->op, rd, in->sym, in->imm);
  case RM_STORE_SYM:
    return riscv_emit_symbol_store(o->e, (RiscvOp)in->op,
                                   rm_reg(o, in->rs2), rd, in->sym, in->imm);
  default:
    return rm_out_flow(o, in, at);
  }
}

static void rm_plan_returns(RmOut *o) {
  RmInst epi[80];
  int count = 0;
  int i;
  o->last_ret = -1;
  for (i = 0; i < o->m->count; i++) {
    if (o->m->code[i].kind == RM_RET && i != o->wrap.bare_ret) {
      count++;
      o->last_ret = i;
    }
  }
  o->shared = count > 1 && rm_epilogue(o->fr, o->p->word, epi) > 2;
}

static int rm_make_labels(RmOut *o) {
  int i;
  o->labels = malloc(((size_t)o->m->nlabel + 1) * sizeof(int));
  if (!o->labels) {
    return 0;
  }
  for (i = 0; i < o->m->nlabel; i++) {
    o->labels[i] = riscv_new_label(o->e);
  }
  o->epilogue = riscv_new_label(o->e);
  o->outside = o->scratch ? riscv_new_label(o->e) : -1;
  return o->epilogue >= 0;
}

static unsigned char *rm_branch_targets(const RmFunc *m) {
  unsigned char *heads;
  unsigned char *seen;
  int i;
  if (rm_objective() != RM_OBJECTIVE_SPEED) {
    return NULL;
  }
  heads = calloc((size_t)m->nlabel + 1, 1);
  seen = calloc((size_t)m->nlabel + 1, 1);
  if (!heads || !seen) {
    free(heads);
    free(seen);
    return NULL;
  }
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (in->obj < 0 || in->obj >= m->nlabel) {
      continue;
    }
    if (in->kind == RM_LABEL) {
      seen[in->obj] = 1;
    } else if (in->kind == RM_BRANCH || in->kind == RM_JUMP) {
      heads[in->obj] |= seen[in->obj] ? 1 : 2;
    }
  }
  free(seen);
  return heads;
}

static int rm_head_run(const RmFunc *m, const unsigned char *heads, int at) {
  int found = 0;
  int i;
  if (at > 0 && m->code[at - 1].kind == RM_LABEL) {
    return 0;
  }
  for (i = at; i < m->count && m->code[i].kind == RM_LABEL; i++) {
    found |= heads[m->code[i].obj];
  }
  return found;
}

static int rm_entered_by_jump(const RmFunc *m, int at) {
  int i;
  for (i = at - 1; i >= 0; i--) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_LABEL) {
      continue;
    }
    if (in->kind == RM_JUMP) {
      int k;
      for (k = i + 1; k < m->count && m->code[k].kind == RM_LABEL; k++) {
        if (m->code[k].obj == in->obj) {
          return 0;
        }
      }
      return 1;
    }
    return in->kind == RM_RET ||
           (in->kind == RM_CALL && (in->flags & RM_F_TAIL));
  }
  return 0;
}

static int rm_cold_label(const RmFunc *m, int obj) {
  int i;
  for (i = 0; i + 1 < m->count; i++) {
    const RmInst *next = &m->code[i + 1];
    if (m->code[i].kind == RM_LABEL && m->code[i].obj == obj &&
        next->kind == RM_OP && next->op == RISCV_OP_EBREAK) {
      return 1;
    }
  }
  return 0;
}

static void rm_report_checks(const RvProgram *p, const RvFnInfo *info,
                             const RmFunc *m) {
  int i;
  int kept = 0;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if ((in->kind == RM_BRANCH || in->kind == RM_JUMP) &&
        rm_cold_label(m, in->obj)) {
      kept++;
    }
  }
  if (kept) {
    long long count = kept;
    rv_fact(p->mir_report != 0, RV_FACT_CHECKS_KEPT, info->fn->name, NULL,
            &count, 1, "riscv-checks-kept %s %d\n", info->fn->name, kept);
  }
}

static int rm_dbg_writes(const RiscvItem *it, int rd) {
  const RiscvOpInfo *info;
  if (it->kind == RISCV_ITEM_LABEL_ADDRESS ||
      it->kind == RISCV_ITEM_SYMBOL_PAIR) {
    return it->inst.rd == rd && !riscv_op_freg(it->inst.op, RISCV_F_RD);
  }
  if (it->kind != RISCV_ITEM_INST || it->inst.rd != rd ||
      riscv_op_freg(it->inst.op, RISCV_F_RD)) {
    return 0;
  }
  info = riscv_op_info(it->inst.op);
  if (!info) {
    return 0;
  }
  switch (info->format) {
  case RISCV_FMT_R:
  case RISCV_FMT_I:
  case RISCV_FMT_SHIFT:
  case RISCV_FMT_U:
  case RISCV_FMT_UNARY:
  case RISCV_FMT_RBS:
  case RISCV_FMT_LOAD:
    return 1;
  default:
    return 0;
  }
}

static int rm_dbg_writes_f(const RiscvItem *it, int rd) {
  const RiscvOpInfo *info;
  if (it->kind != RISCV_ITEM_INST || it->inst.rd != rd ||
      !riscv_op_freg(it->inst.op, RISCV_F_RD)) {
    return 0;
  }
  info = riscv_op_info(it->inst.op);
  if (!info) {
    return 0;
  }
  switch (info->format) {
  case RISCV_FMT_FR:
  case RISCV_FMT_FR4:
  case RISCV_FMT_FUNARY:
  case RISCV_FMT_FRN:
  case RISCV_FMT_FUNARYN:
    return 1;
  default:
    return 0;
  }
}

static int rm_dbg_word(int op) {
  switch (op) {
  case RISCV_OP_ADD:
    return RISCV_OP_ADDW;
  case RISCV_OP_SUB:
    return RISCV_OP_SUBW;
  case RISCV_OP_MUL:
    return RISCV_OP_MULW;
  case RISCV_OP_ADDI:
    return RISCV_OP_ADDIW;
  default:
    return -1;
  }
}

static void rm_dbg_item(const RvProgram *p, const RvFnInfo *info,
                        RiscvEmit *e, size_t before, const RmInst *in,
                        int rd) {
  const RvDebugDef *d;
  size_t at = (size_t)in->dbg - 1;
  int fp = in->kind == RM_OP && riscv_op_freg((RiscvOp)in->op, RISCV_F_RD);
  size_t k;
  rd -= fp ? 32 : 0;
  if (!p->debug_locals || at >= p->debug_def_count ||
      p->debug_defs[at].owner != info || rd < (fp ? 0 : 1) || rd >= 32) {
    return;
  }
  d = &p->debug_defs[at];
  if (d->kind != in->kind || d->imm != in->imm ||
      (d->op != in->op && !(d->narrow && in->kind == RM_OP &&
                            rm_dbg_word(d->op) == in->op))) {
    return;
  }
  for (k = e->item_count; k > before; k--) {
    if (fp ? rm_dbg_writes_f(&e->items[k - 1], rd)
           : rm_dbg_writes(&e->items[k - 1], rd)) {
      e->items[k - 1].dbg = in->dbg;
      return;
    }
  }
}

static size_t rm_dbg_group(const RvProgram *p, const RmFunc *m) {
  int i;
  for (i = 0; p->debug_locals && i < m->count; i++) {
    size_t at = (size_t)m->code[i].dbg - 1;
    if (m->code[i].dbg > 0 && at < p->debug_def_count) {
      return p->debug_defs[at].group;
    }
  }
  return (size_t)-1;
}

static void rm_dbg_frame(const RvProgram *p, const RvFnInfo *info,
                         RiscvEmit *e, size_t before, int obj, int rd,
                         size_t m_group) {
  size_t k;
  if (!p->debug_locals || rd <= 0 || rd >= 32 || e->item_count != before + 1 ||
      e->items[before].kind != RISCV_ITEM_INST ||
      e->items[before].inst.op != RISCV_OP_ADDI ||
      e->items[before].inst.rs1 != RISCV_SP ||
      e->items[before].inst.rd != rd) {
    return;
  }
  for (k = 0; k < p->debug_def_count; k++) {
    const RvDebugDef *d = &p->debug_defs[k];
    if (d->owner == info && d->group == m_group && d->kind == 0xfe &&
        d->imm == obj) {
      e->items[before].dbg = (int)k + 1;
      return;
    }
  }
}

static int rm_dbg_calls(const RiscvItem *it) {
  if (it->kind == RISCV_ITEM_INST) {
    return it->inst.op == RISCV_OP_JALR && it->inst.rd == RISCV_RA;
  }
  return (it->kind == RISCV_ITEM_CALL || it->kind == RISCV_ITEM_SYMBOL_CALL) &&
         it->inst.rd == RISCV_RA;
}

static void rm_dbg_call(const RvProgram *p, const RvFnInfo *info,
                        RiscvEmit *e, size_t before, const RmInst *in) {
  size_t at = (size_t)in->dbg - 1;
  if (!p->debug_locals || at >= p->debug_def_count ||
      p->debug_defs[at].owner != info ||
      p->debug_defs[at].kind != RM_CALL || e->item_count != before + 1 ||
      !rm_dbg_calls(&e->items[before])) {
    return;
  }
  e->items[before].dbg = in->dbg;
}

static void rm_dbg_note_item(const RmOut *o, size_t before, const RmInst *in,
                             size_t group) {
  if (in->dbg && in->kind == RM_CALL) {
    rm_dbg_call(o->p, o->info, o->e, before, in);
  } else if (in->dbg) {
    rm_dbg_item(o->p, o->info, o->e, before, in, rm_reg(o, in->rd));
  } else if (in->kind == RM_FRAME && in->imm == 0) {
    rm_dbg_frame(o->p, o->info, o->e, before, in->obj, rm_reg(o, in->rd),
                 group);
  }
}

static void rm_dbg_site(RiscvEmit *e, size_t before, unsigned site) {
  size_t k;
  for (k = before; site && k < e->item_count; k++) {
    e->items[k].site = site;
  }
}

int rm_emit(RvProgram *p, RvFnInfo *info, const RmFunc *m, const RmFrame *fr,
            RiscvEmit *e, int scratch) {
  unsigned char *heads;
  size_t group;
  RmOut o;
  RmInst pro[80];
  int n;
  int i;
  int ok;
  memset(&o, 0, sizeof(o));
  o.vexit = -1;
  o.p = p;
  o.info = info;
  o.m = m;
  o.fr = fr;
  o.e = e;
  o.scratch = scratch;
  if (!scratch && e == p->e && rv_fact_wanted(p->mir_report != 0)) {
    rm_report_checks(p, info, m);
  }
  ok = rm_make_labels(&o);
  rm_wrap_plan(m, fr, &o.wrap);
  rm_plan_returns(&o);
  if (ok && scratch) {
    ok = riscv_bind_label(e, o.outside);
  }
  ok = ok && (scratch || !m->handler || riscv_emit_align(e, 4));
  ok = ok && riscv_bind_label(e, scratch ? riscv_new_label(e) : info->label);
  ok = ok && rm_out_line(&o, &info->fn->location);
  o.vexit = m->handler && info->vsave ? riscv_new_label(e) : -1;
  ok = ok && (o.vexit < 0 || rm_vsave_entry(e, p->xlen));
  n = rm_prologue(fr, p->word, pro);
  heads = ok ? rm_branch_targets(m) : NULL;
  group = rm_dbg_group(p, m);
  for (i = 0; ok && i < m->count; i++) {
    const RmSite *site = scratch ? NULL : rm_site_at(p, info, i);
    if (heads && i != o.wrap.prologue_at) {
      int run = rm_head_run(m, heads, i);
      if (run && rm_entered_by_jump(m, i)) {
        ok = riscv_emit_align(e, 4);
      } else if (run) {
        ok = riscv_emit_soft_align(e);
      }
    }
    if (i == o.wrap.prologue_at) {
      ok = rm_out_list(&o, pro, n);
    }
    if (site) {
      ok = ok && rm_out_line(&o, m->code[i].src) &&
           (rm_outline_tail(p, site->fragment)
                ? riscv_emit_jump(e, rm_outline_label(p, site->fragment))
                : riscv_emit_call(e, rm_outline_label(p, site->fragment)));
      i += site->length - 1;
      continue;
    }
    {
      size_t before = e->item_count;
      ok = ok && rm_out_inst(&o, &m->code[i], i);
      if (ok && !scratch && e == p->e) {
        rm_dbg_note_item(&o, before, &m->code[i], group);
        rm_dbg_site(e, before, m->code[i].site);
      }
    }
  }
  free(heads);
  ok = ok && (o.vexit < 0 || rm_vsave_exit(e, p->xlen, o.vexit));
  free(o.labels);
  return ok && !riscv_emit_failed(e);
}

static int rm_fragment_out(RvProgram *p, RvFnInfo *info, const RmInst *code,
                           int count, RiscvEmit *e, int scratch) {
  RmOut o;
  RmFunc m;
  RmFrame fr;
  int i;
  int ok;
  memset(&o, 0, sizeof(o));
  o.vexit = -1;
  memset(&m, 0, sizeof(m));
  memset(&fr, 0, sizeof(fr));
  m.code = (RmInst *)code;
  m.count = count;
  m.xlen = p->xlen;
  o.p = p;
  o.info = info;
  o.m = &m;
  o.fr = &fr;
  o.e = e;
  o.scratch = scratch;
  o.wrap.prologue_at = -1;
  o.wrap.bare_ret = -1;
  ok = rm_make_labels(&o);
  if (ok && scratch) {
    ok = riscv_bind_label(e, o.outside);
  }
  for (i = 0; ok && i < count; i++) {
    ok = rm_out_inst(&o, &code[i], i);
  }
  free(o.labels);
  return ok && !riscv_emit_failed(e);
}

int rm_emit_fragment(RvProgram *p, RvFnInfo *info, const RmInst *code,
                     int count) {
  return rm_fragment_out(p, info, code, count, p->e, 0);
}

int rm_emit_fragment_bytes(RvProgram *p, RvFnInfo *info, const RmInst *in) {
  RiscvEmit e;
  int bytes = -1;
  riscv_emit_init(&e, p->xlen);
  riscv_emit_set_extensions(&e, riscv_emit_extensions(p->e));
  if (rm_fragment_out(p, info, in, 1, &e, 1) && riscv_emit_finalize(&e)) {
    bytes = (int)e.code_size;
  }
  riscv_emit_free(&e);
  return bytes;
}
