#include "codegen/binary/riscv_image.h"

#include <stdlib.h>
#include <string.h>

#define RV_PL_SLOTS 16

typedef struct {
  int top;
  int zero;
  uint32_t regs;
  uint32_t fregs;
  int sp_known;
  int64_t sp;
  int slot_count;
  int64_t slots[RV_PL_SLOTS];
} RvPlState;

typedef struct {
  const RvProgram *p;
  const RiscvEmit *e;
  size_t first;
  size_t count;
  int size;
  int escape;
  RvPlState *in;
  size_t def_first;
  size_t def_count;
  int fonly;
  int half;
  int upper;
  const unsigned char *mine;
  unsigned char *hide;
} RvPlWalk;

static int rv_pl_inside(const RvPlWalk *w, int label, size_t *at) {
  size_t item;
  if (label < 0 || label >= w->e->label_count) {
    return 0;
  }
  item = w->e->label_item[label];
  if (item < w->first || item >= w->first + w->count) {
    return 0;
  }
  *at = item - w->first;
  return 1;
}

static int rv_pl_function_label(const RvProgram *p, int label) {
  size_t i;
  for (i = 0; i < p->fn_count; i++) {
    if (p->fns[i].label == label && p->fns[i].fn) {
      return 1;
    }
  }
  return 0;
}

static uint32_t rv_pl_clobbers(const RvProgram *p, int label) {
  uint32_t full = 0xffffffffu;
  size_t i;
  for (i = 0; i < p->fn_count; i++) {
    const RvFnInfo *f = &p->fns[i];
    if (f->label == label && f->fn) {
      if (!f->mir_done || f->fn->is_naked || f->fn->is_interrupt) {
        return full;
      }
      return f->mir_writes | f->mir_writes_real | (1u << RISCV_RA);
    }
  }
  return full;
}

static int rv_pl_load_size(RiscvOp op) {
  switch (op) {
  case RISCV_OP_LB:
  case RISCV_OP_LBU:
  case RISCV_OP_SB:
    return 1;
  case RISCV_OP_LH:
  case RISCV_OP_LHU:
  case RISCV_OP_SH:
    return 2;
  case RISCV_OP_LW:
  case RISCV_OP_LWU:
  case RISCV_OP_SW:
  case RISCV_OP_FLW:
  case RISCV_OP_FSW:
    return 4;
  case RISCV_OP_LD:
  case RISCV_OP_SD:
  case RISCV_OP_FLD:
  case RISCV_OP_FSD:
    return 8;
  default:
    return 0;
  }
}

static int rv_pl_memory_size(RiscvOp op, RiscvFormat format) {
  int size = rv_pl_load_size(op);
  if (size) {
    return size;
  }
  return format == RISCV_FMT_FSTORE || format == RISCV_FMT_FLOAD ? 8 : 16;
}

static void rv_pl_clear(RvPlState *s) {
  s->slot_count = 0;
}

static void rv_pl_lose(RvPlState *s) {
  s->regs = 0;
  s->fregs = 0;
  s->sp_known = 0;
  rv_pl_clear(s);
}

static int rv_pl_has_slot(const RvPlState *s, int64_t at) {
  int k;
  for (k = 0; k < s->slot_count; k++) {
    if (s->slots[k] == at) {
      return 1;
    }
  }
  return 0;
}

static void rv_pl_store(const RvPlWalk *w, RvPlState *s, int64_t at,
                        int size) {
  int k = 0;
  while (k < s->slot_count) {
    int64_t o = s->slots[k];
    if (at < o + w->size && o < at + size) {
      s->slots[k] = s->slots[--s->slot_count];
    } else {
      k++;
    }
  }
}

static void rv_pl_add_slot(RvPlState *s, int64_t at) {
  if (!rv_pl_has_slot(s, at) && s->slot_count < RV_PL_SLOTS) {
    s->slots[s->slot_count++] = at;
  }
}

static void rv_pl_write(RvPlState *s, int rd) {
  if (rd == RISCV_SP) {
    s->sp_known = 0;
    rv_pl_clear(s);
  }
  if (rd > 0 && rd < 32) {
    s->regs &= ~(1u << rd);
  }
}

static int rv_pl_holds(const RvPlState *s, int reg) {
  return reg > 0 && reg < 32 && ((s->regs >> reg) & 1u);
}

static int rv_pl_fholds(const RvPlState *s, int reg) {
  return reg >= 0 && reg < 32 && ((s->fregs >> reg) & 1u);
}

static int rv_pl_copy_source(const RiscvInst *in) {
  if (in->op == RISCV_OP_ADDI && in->imm == 0) {
    return in->rs1;
  }
  if (in->op == RISCV_OP_ADD || in->op == RISCV_OP_OR ||
      in->op == RISCV_OP_XOR) {
    if (in->rs2 == RISCV_ZERO) {
      return in->rs1;
    }
    if (in->rs1 == RISCV_ZERO) {
      return in->rs2;
    }
  }
  return -1;
}

static void rv_pl_memory(const RvPlWalk *w, RvPlState *s, const RiscvInst *in,
                         RiscvFormat format) {
  int size = rv_pl_memory_size(in->op, format);
  if (in->rs1 == RISCV_SP && s->sp_known) {
    int64_t at = s->sp + in->imm;
    rv_pl_store(w, s, at, size);
    if (size >= w->size && size <= 8 &&
        ((format == RISCV_FMT_S &&
          (rv_pl_holds(s, in->rs2) || (s->zero && in->rs2 == RISCV_ZERO))) ||
         (format == RISCV_FMT_FSTORE && rv_pl_fholds(s, in->rs2)))) {
      rv_pl_add_slot(s, at);
    }
  } else if (in->rs1 == RISCV_SP || w->escape) {
    rv_pl_clear(s);
  }
}

static void rv_pl_fload(const RvPlWalk *w, RvPlState *s,
                         const RiscvInst *in) {
  int size = rv_pl_load_size(in->op);
  int hit = in->rs1 == RISCV_SP && s->sp_known && size >= w->size &&
            rv_pl_has_slot(s, s->sp + in->imm);
  if (in->rd >= 0 && in->rd < 32) {
    s->fregs &= ~(1u << in->rd);
    s->fregs |= hit ? 1u << in->rd : 0;
  }
}

static int rv_pl_fcopy(const RvPlWalk *w, const RiscvInst *in) {
  if (in->rs1 != in->rs2) {
    return -1;
  }
  if (in->op == RISCV_OP_FSGNJ_D || (in->op == RISCV_OP_FSGNJ_S &&
                                     w->size == 4)) {
    return in->rs1;
  }
  return -1;
}

static int rv_pl_bits(const RvPlWalk *w, RiscvOp op, RiscvOp four,
                      RiscvOp eight) {
  return (op == four && w->size == 4) || (op == eight && w->size == 8);
}

static void rv_pl_fplain(const RvPlWalk *w, RvPlState *s,
                         const RiscvInst *in) {
  int from = rv_pl_fcopy(w, in);
  int held = (from >= 0 && rv_pl_fholds(s, from)) ||
             (rv_pl_bits(w, in->op, RISCV_OP_FMV_W_X, RISCV_OP_FMV_D_X) &&
              !w->fonly && rv_pl_holds(s, in->rs1));
  if (in->rd < 0 || in->rd >= 32) {
    return;
  }
  s->fregs &= ~(1u << in->rd);
  s->fregs |= held ? 1u << in->rd : 0;
}

static void rv_pl_load(const RvPlWalk *w, RvPlState *s, const RiscvInst *in) {
  int size = rv_pl_load_size(in->op);
  int hit = in->rs1 == RISCV_SP && s->sp_known && size >= w->size &&
            rv_pl_has_slot(s, s->sp + in->imm);
  rv_pl_write(s, in->rd);
  if (hit && in->rd > 0 && in->rd < 32 && in->rd != RISCV_SP) {
    s->regs |= 1u << in->rd;
  }
}

static int rv_pl_writes_rd(RiscvFormat format) {
  switch (format) {
  case RISCV_FMT_R:
  case RISCV_FMT_I:
  case RISCV_FMT_SHIFT:
  case RISCV_FMT_U:
  case RISCV_FMT_CSR:
  case RISCV_FMT_CSR_IMM:
  case RISCV_FMT_UNARY:
  case RISCV_FMT_RBS:
  case RISCV_FMT_RNUM:
  case RISCV_FMT_FR:
  case RISCV_FMT_FR4:
  case RISCV_FMT_FUNARY:
  case RISCV_FMT_FRN:
  case RISCV_FMT_FUNARYN:
  case RISCV_FMT_FLOAD:
    return 1;
  default:
    return 0;
  }
}

static void rv_pl_plain(const RvPlWalk *w, RvPlState *s,
                        const RiscvInst *in) {
  int from = rv_pl_copy_source(in);
  int held = (from >= 0 && rv_pl_holds(s, from)) ||
             (from == RISCV_ZERO && s->zero) ||
             (in->op == RISCV_OP_ADDI && in->rs1 == RISCV_ZERO &&
              in->imm == 0 && s->zero) ||
             (rv_pl_bits(w, in->op, RISCV_OP_FMV_X_W, RISCV_OP_FMV_X_D) &&
              !w->fonly && rv_pl_fholds(s, in->rs1));
  if (in->op == RISCV_OP_ADDI && in->rd == RISCV_SP && in->rs1 == RISCV_SP) {
    if (s->sp_known) {
      s->sp += in->imm;
    }
    return;
  }
  if (riscv_op_freg(in->op, RISCV_F_RD)) {
    return;
  }
  rv_pl_write(s, in->rd);
  if (held && in->rd > 0 && in->rd != RISCV_SP) {
    s->regs |= 1u << in->rd;
  }
}

static void rv_pl_call(const RvPlWalk *w, RvPlState *s, int known);
static int rv_pl_is_call(const RiscvItem *it);
static void rv_pl_kind(const RvPlWalk *w, const RiscvItem *it,
                       RvPlState *s);

static void rv_pl_inst(const RvPlWalk *w, RvPlState *s, const RiscvInst *in) {
  const RiscvOpInfo *info = riscv_op_info(in->op);
  RiscvFormat format = info ? info->format : RISCV_FMT_STACK;
  if (in->op == RISCV_OP_JALR) {
    if (in->rd != RISCV_ZERO) {
      rv_pl_call(w, s, 1);
    }
  } else if (format == RISCV_FMT_LOAD) {
    rv_pl_load(w, s, in);
  } else if (format == RISCV_FMT_FLOAD) {
    rv_pl_fload(w, s, in);
  } else if (rv_pl_writes_rd(format) &&
             riscv_op_freg(in->op, RISCV_F_RD)) {
    rv_pl_fplain(w, s, in);
  } else if (format == RISCV_FMT_S || format == RISCV_FMT_FSTORE) {
    rv_pl_memory(w, s, in, format);
  } else if (format == RISCV_FMT_AMO || format == RISCV_FMT_LR ||
             format == RISCV_FMT_CBO) {
    rv_pl_memory(w, s, in, format);
    rv_pl_clear(s);
    rv_pl_write(s, in->rd);
  } else if (format == RISCV_FMT_FIXED) {
    rv_pl_call(w, s, 1);
  } else if (rv_pl_writes_rd(format)) {
    rv_pl_plain(w, s, in);
  } else {
    rv_pl_lose(s);
  }
}

static void rv_pl_call(const RvPlWalk *w, RvPlState *s, int known) {
  s->regs &= (1u << 8) | (1u << 9) | (0x3ffu << 18);
  s->fregs = 0;
  if (!known) {
    rv_pl_lose(s);
  } else if (w->escape) {
    rv_pl_clear(s);
  }
}

static void rv_pl_routine(const RvPlWalk *w, RvPlState *s, int label,
                          int link) {
  size_t at;
  int n;
  if (label < 0 || label >= w->e->label_count) {
    rv_pl_lose(s);
    return;
  }
  rv_pl_write(s, link);
  at = w->e->label_item[label];
  for (n = 0; n < 64 && at < w->e->item_count; n++, at++) {
    const RiscvItem *it = &w->e->items[at];
    if (it->kind == RISCV_ITEM_LABEL || it->kind == RISCV_ITEM_ALIGN) {
      continue;
    }
    if (it->kind != RISCV_ITEM_INST) {
      break;
    }
    if (it->inst.op == RISCV_OP_JALR) {
      if (it->inst.rd == RISCV_ZERO && it->inst.rs1 == link &&
          it->inst.imm == 0) {
        return;
      }
      break;
    }
    rv_pl_inst(w, s, &it->inst);
  }
  rv_pl_lose(s);
}

static int rv_pl_mine(const RvPlWalk *w, const RiscvItem *it) {
  size_t at = (size_t)it->dbg - 1;
  return w->mine && it->dbg > 0 && at >= w->def_first &&
         at < w->def_first + w->def_count && w->mine[at - w->def_first];
}

static int rv_pl_upper_lost(const RvPlWalk *w, const RiscvItem *it) {
  const RvProgram *p = w->p;
  size_t at = (size_t)it->dbg - 1;
  return w->half == 2 && it->dbg > 0 && w->mine &&
         at >= w->def_first && at + 1 < w->def_first + w->def_count &&
         w->mine[at + 1 - w->def_first] &&
         p->debug_defs[at].half == 1 &&
         (p->debug_defs[at + 1].kind == 0xfd ||
          p->debug_defs[at + 1].kind == 0xfc) &&
         p->debug_defs[at + 1].name == p->debug_defs[at].name;
}

static void rv_pl_tag(const RvPlWalk *w, const RiscvItem *it,
                      RvPlState *s) {
  int rd = it->inst.rd;
  if (rv_pl_upper_lost(w, it)) {
    s->regs = 0;
    s->fregs = 0;
    s->slot_count = 0;
    s->zero = w->p->debug_defs[it->dbg].kind == 0xfc;
    return;
  }
  if (!rv_pl_mine(w, it)) {
    return;
  }
  s->zero = 0;
  if (rv_pl_is_call(it)) {
    rd = RISCV_A0;
  }
  s->slot_count = 0;
  s->fregs = 0;
  if (w->fonly && !(it->kind == RISCV_ITEM_INST &&
                    riscv_op_freg(it->inst.op, RISCV_F_RD))) {
    s->regs = 0;
    return;
  }
  if (it->kind == RISCV_ITEM_INST &&
      riscv_op_freg(it->inst.op, RISCV_F_RD)) {
    s->regs = 0;
    s->fregs = rd >= 0 && rd < 32 ? 1u << rd : 0;
    return;
  }
  s->regs = rd > 0 && rd < 32 && rd != RISCV_SP ? 1u << rd : 0;
}

static void rv_pl_step(const RvPlWalk *w, const RiscvItem *it,
                       RvPlState *s) {
  rv_pl_kind(w, it, s);
  rv_pl_tag(w, it, s);
}

static void rv_pl_kind(const RvPlWalk *w, const RiscvItem *it,
                       RvPlState *s) {
  switch (it->kind) {
  case RISCV_ITEM_INST:
    rv_pl_inst(w, s, &it->inst);
    break;
  case RISCV_ITEM_CALL:
  case RISCV_ITEM_JUMP:
    if (it->inst.rd != RISCV_ZERO &&
        rv_pl_function_label(w->p, it->label)) {
      uint32_t clobbers = rv_pl_clobbers(w->p, it->label);
      uint32_t kept = s->regs & ~clobbers;
      uint32_t fkept = s->fregs & ((1u << 8) | (1u << 9) | (0x3ffu << 18));
      rv_pl_call(w, s, 1);
      if (w->mine) {
        s->regs |= kept;
        s->fregs |= clobbers != 0xffffffffu ? fkept : 0;
      }
    } else if (it->inst.rd != RISCV_ZERO) {
      rv_pl_routine(w, s, it->label, it->inst.rd);
    }
    break;
  case RISCV_ITEM_SYMBOL_CALL:
    rv_pl_write(s, it->base);
    if (it->inst.rd != RISCV_ZERO) {
      rv_pl_call(w, s, it->inst.rd == RISCV_RA && it->base == RISCV_RA);
    }
    break;
  case RISCV_ITEM_LABEL_ADDRESS:
  case RISCV_ITEM_SYMBOL_PAIR:
    rv_pl_write(s, it->base);
    if (!riscv_op_freg(it->inst.op, RISCV_F_RD)) {
      rv_pl_write(s, it->inst.rd);
    }
    break;
  case RISCV_ITEM_LABEL:
  case RISCV_ITEM_BRANCH:
  case RISCV_ITEM_ALIGN:
    break;
  default:
    rv_pl_lose(s);
    break;
  }
}

static int rv_pl_join(RvPlState *to, const RvPlState *from) {
  RvPlState old = *to;
  int k = 0;
  if (to->top) {
    *to = *from;
    return 1;
  }
  to->regs &= from->regs;
  to->fregs &= from->fregs;
  to->zero &= from->zero;
  if (!from->sp_known || from->sp != to->sp) {
    to->sp_known = 0;
  }
  while (k < to->slot_count) {
    if (!rv_pl_has_slot(from, to->slots[k])) {
      to->slots[k] = to->slots[--to->slot_count];
    } else {
      k++;
    }
  }
  return old.regs != to->regs || old.fregs != to->fregs ||
         old.zero != to->zero ||
         old.sp_known != to->sp_known ||
         old.slot_count != to->slot_count;
}

static int rv_pl_exits(const RiscvItem *it) {
  if (it->kind == RISCV_ITEM_SYMBOL_CALL && it->inst.rd == RISCV_ZERO) {
    return 1;
  }
  return it->kind == RISCV_ITEM_INST && it->inst.op == RISCV_OP_JALR &&
         it->inst.rd == RISCV_ZERO;
}

static int rv_pl_flow(RvPlWalk *w, size_t i, const RvPlState *out) {
  const RiscvItem *it = &w->e->items[w->first + i];
  size_t to;
  int changed = 0;
  if (it->kind == RISCV_ITEM_BRANCH ||
      (it->kind == RISCV_ITEM_JUMP && it->inst.rd == RISCV_ZERO)) {
    if (rv_pl_inside(w, it->label, &to)) {
      changed |= rv_pl_join(&w->in[to], out);
    }
    if (it->kind == RISCV_ITEM_JUMP) {
      return changed;
    }
  }
  if (rv_pl_exits(it) || i + 1 >= w->count) {
    return changed;
  }
  return changed | rv_pl_join(&w->in[i + 1], out);
}

static int rv_pl_usable(RvPlWalk *w) {
  size_t i;
  for (i = 0; i < w->count; i++) {
    const RiscvItem *it = &w->e->items[w->first + i];
    const RiscvInst *in = &it->inst;
    if ((it->kind == RISCV_ITEM_DATA && it->byte_count) ||
        it->kind == RISCV_ITEM_LABEL_DISTANCE ||
        (it->kind == RISCV_ITEM_INST && in->op == RISCV_OP_JAL) ||
        (it->kind == RISCV_ITEM_INST && in->op == RISCV_OP_JALR &&
         in->rd == RISCV_ZERO && in->rs1 != RISCV_RA)) {
      return 0;
    }
    if (it->kind == RISCV_ITEM_INST) {
      const RiscvOpInfo *info = riscv_op_info(in->op);
      RiscvFormat format = info ? info->format : RISCV_FMT_STACK;
      int store = format == RISCV_FMT_S || format == RISCV_FMT_FSTORE;
      int memory = store || format == RISCV_FMT_LOAD ||
                   format == RISCV_FMT_FLOAD;
      int bump = in->op == RISCV_OP_ADDI && in->rd == RISCV_SP &&
                 in->rs1 == RISCV_SP;
      if ((memory && store && in->rs2 == RISCV_SP) ||
          (!memory && !bump &&
           (in->rs1 == RISCV_SP || in->rs2 == RISCV_SP))) {
        w->escape = 1;
      }
    }
  }
  return 1;
}

static void rv_pl_solve(RvPlWalk *w, const RvPlState *entry) {
  int changed = 1;
  int rounds = 0;
  size_t i;
  for (i = 0; i < w->count; i++) {
    w->in[i].top = 1;
  }
  w->in[0] = *entry;
  while (changed && rounds++ < 64) {
    changed = 0;
    for (i = 0; i < w->count; i++) {
      RvPlState out;
      if (w->in[i].top) {
        continue;
      }
      out = w->in[i];
      rv_pl_step(w, &w->e->items[w->first + i], &out);
      changed |= rv_pl_flow(w, i, &out);
    }
  }
  if (changed) {
    for (i = 0; i < w->count; i++) {
      w->in[i].top = 1;
    }
  }
}

static int rv_pl_expr(const RvPlState *s, int prefer, unsigned char *expr) {
  int k;
  int reg = -1;
  if (s->top) {
    return 0;
  }
  if (prefer > 0 && rv_pl_holds(s, prefer)) {
    reg = prefer;
  }
  for (k = 1; reg < 0 && k < 32; k++) {
    if (rv_pl_holds(s, k)) {
      reg = k;
    }
  }
  if (reg > 0) {
    expr[0] = (unsigned char)(0x50 + reg);
    return 1;
  }
  for (k = 0; k < 32; k++) {
    if (rv_pl_fholds(s, k)) {
      expr[0] = 0x90;
      expr[1] = (unsigned char)(32 + k);
      return 2;
    }
  }
  if (s->sp_known && s->slot_count) {
    int64_t off = s->slots[0] - s->sp;
    int n = 1;
    expr[0] = 0x72;
    do {
      unsigned char byte = (unsigned char)(off & 0x7f);
      int done;
      off >>= 7;
      done = (off == 0 && !(byte & 0x40)) || (off == -1 && (byte & 0x40));
      expr[n++] = done ? byte : (unsigned char)(byte | 0x80);
      if (done) {
        break;
      }
    } while (n < 11);
    return n;
  }
  return 0;
}

static int rv_pl_is_call(const RiscvItem *it) {
  if (it->kind == RISCV_ITEM_INST) {
    return it->inst.op == RISCV_OP_JALR && it->inst.rd != RISCV_ZERO;
  }
  return it->inst.rd != RISCV_ZERO &&
         (it->kind == RISCV_ITEM_CALL || it->kind == RISCV_ITEM_SYMBOL_CALL ||
          it->kind == RISCV_ITEM_JUMP);
}

static int rv_pl_append(RvDwarfVariable *v, uint64_t from, uint64_t to,
                        const unsigned char *expr, int size) {
  RvDwarfRange *r;
  if (v->range_count) {
    r = &v->ranges[v->range_count - 1];
    if (r->to == from && r->size == size && memcmp(r->expr, expr, size) == 0) {
      r->to = to;
      return 1;
    }
  }
  if ((v->range_count & (v->range_count + 1)) == 0 || v->range_count == 0) {
    RvDwarfRange *grown =
        realloc(v->ranges, (v->range_count * 2 + 2) * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    v->ranges = grown;
  }
  r = &v->ranges[v->range_count++];
  r->from = from;
  r->to = to;
  r->size = size;
  memcpy(r->expr, expr, (size_t)size);
  return 1;
}

static int rv_pl_ranges(RvPlWalk *w, RvDwarfVariable *v, size_t base) {
  size_t i;
  int prefer = -1;
  for (i = 0; i < w->count; i++) {
    const RiscvItem *it = &w->e->items[w->first + i];
    RvPlState s = w->in[i];
    unsigned char expr[12];
    int size;
    if (!it->size || it->offset < base) {
      continue;
    }
    if (!s.top && rv_pl_is_call(it)) {
      rv_pl_kind(w, it, &s);
    }
    size = w->hide && w->hide[i] ? 0 : rv_pl_expr(&s, prefer, expr);
    prefer = size == 1 ? expr[0] - 0x50 : -1;
    if (size && !rv_pl_append(v, it->offset - base,
                              it->offset - base + it->size, expr, size)) {
      return 0;
    }
  }
  v->located = v->range_count != 0;
  return 1;
}

static const RiscvLine *rv_pl_line(const RiscvEmit *e, size_t item) {
  size_t low = 0;
  size_t high = e->line_count;
  while (low < high) {
    size_t mid = low + (high - low) / 2;
    if (e->lines[mid].item <= item) {
      low = mid + 1;
    } else {
      high = mid;
    }
  }
  return low ? &e->lines[low - 1] : NULL;
}

static int rv_pl_breaks(const RiscvItem *it) {
  return it->kind == RISCV_ITEM_LABEL || it->kind == RISCV_ITEM_BRANCH ||
         (it->kind == RISCV_ITEM_JUMP && it->inst.rd == RISCV_ZERO) ||
         rv_pl_exits(it);
}

static int rv_pl_order(const RiscvLine *at, const RiscvLine *def) {
  if (!at || !def || !at->file || !def->file ||
      strcmp(at->file, def->file) != 0 || at->line == def->line) {
    return 0;
  }
  return at->line < def->line ? -1 : 1;
}

static void rv_pl_hide_around(RvPlWalk *w, size_t d) {
  const RiscvLine *def = rv_pl_line(w->e, w->first + d);
  size_t k;
  for (k = d; k > 0; k--) {
    const RiscvItem *it = &w->e->items[w->first + k - 1];
    if (rv_pl_breaks(it) || rv_pl_mine(w, it)) {
      break;
    }
    if (rv_pl_order(rv_pl_line(w->e, w->first + k - 1), def) > 0) {
      w->hide[k - 1] = 1;
    }
  }
  for (k = d + 1; k < w->count; k++) {
    const RiscvItem *it = &w->e->items[w->first + k];
    if (it->kind == RISCV_ITEM_LABEL || rv_pl_mine(w, it)) {
      break;
    }
    if (rv_pl_order(rv_pl_line(w->e, w->first + k), def) < 0) {
      w->hide[k] = 1;
    }
    if (rv_pl_breaks(it)) {
      break;
    }
  }
}

static int rv_pl_hiding(RvPlWalk *w) {
  size_t i;
  w->hide = calloc(w->count, 1);
  if (!w->hide) {
    return 0;
  }
  for (i = 0; i < w->count; i++) {
    if (rv_pl_mine(w, &w->e->items[w->first + i])) {
      rv_pl_hide_around(w, i);
    }
  }
  return 1;
}

static int rv_pl_entry(const RvProgram *p, const RvFnInfo *info, size_t k,
                       const int *sizes, RvPlState *entry) {
  RiscvArgSpec specs[64];
  RiscvArgLocation locs[64];
  size_t count = info->fn->parameter_count;
  size_t i;
  if (count > 64) {
    return 0;
  }
  for (i = 0; i < count; i++) {
    specs[i].size = sizes[i];
    specs[i].alignment = sizes[i];
    specs[i].is_variadic = 0;
  }
  if (!rv_layout_args(p, info->fn->name, specs, 0, (int)count, locs, NULL) ||
      locs[k].by_reference) {
    return 0;
  }
  memset(entry, 0, sizeof(*entry));
  entry->sp_known = 1;
  if (locs[k].kind == RISCV_ARG_ON_STACK) {
    entry->slots[0] = locs[k].stack_offset;
    entry->slot_count = 1;
    return 1;
  }
  if (locs[k].kind != RISCV_ARG_IN_REGISTER || locs[k].reg <= 0 ||
      locs[k].reg >= 32) {
    return 0;
  }
  entry->regs = 1u << locs[k].reg;
  return 1;
}

int rv_image_places(const RvProgram *p, const RvFnInfo *info, size_t k,
                    const int *sizes, uint64_t bytes, RvDwarfVariable *v) {
  RvPlWalk w;
  RvPlState entry;
  size_t base;
  size_t last;
  int ok;
  memset(&w, 0, sizeof(w));
  w.p = p;
  w.e = p->e;
  w.size = sizes[k];
  if (info->label < 0 || info->label >= p->e->label_count ||
      !rv_pl_entry(p, info, k, sizes, &entry)) {
    return 1;
  }
  w.first = p->e->label_item[info->label];
  base = p->e->items[w.first].offset;
  last = w.first;
  while (last < p->e->item_count && p->e->items[last].offset < base + bytes) {
    last++;
  }
  w.count = last - w.first;
  if (!w.count || !rv_pl_usable(&w)) {
    return 1;
  }
  w.in = calloc(w.count, sizeof(*w.in));
  if (!w.in) {
    return 0;
  }
  rv_pl_solve(&w, &entry);
  ok = rv_pl_ranges(&w, v, base);
  free(w.in);
  return ok;
}

static int rv_pl_group(RvPlWalk *w, const RvFnInfo *info) {
  const RvProgram *p = w->p;
  size_t group = (size_t)-1;
  size_t i;
  size_t k;
  for (i = 0; i < w->count; i++) {
    const RiscvItem *it = &w->e->items[w->first + i];
    size_t at = (size_t)it->dbg - 1;
    if (it->dbg <= 0 || at >= p->debug_def_count ||
        p->debug_defs[at].owner != info) {
      continue;
    }
    if (group != (size_t)-1 && p->debug_defs[at].group != group) {
      return 0;
    }
    group = p->debug_defs[at].group;
  }
  if (group == (size_t)-1) {
    return 0;
  }
  for (k = group; k < p->debug_def_count && p->debug_defs[k].group == group &&
                  p->debug_defs[k].owner == info;
       k++) {
  }
  w->def_first = group;
  w->def_count = k - group;
  return w->def_count != 0;
}

static int rv_pl_defs(RvPlWalk *w, const char *name,
                      unsigned char *mine) {
  const RvProgram *p = w->p;
  size_t length = strlen(name);
  size_t k;
  int any = 0;
  for (k = w->def_first; k < w->def_first + w->def_count; k++) {
    const RvDebugDef *d = &p->debug_defs[k];
    mine[k - w->def_first] = 0;
    if (d->length == length && strncmp(d->name, name, length) == 0) {
      if ((d->kind == 0xfd || d->kind == 0xfc) && d->half == 2 && w->half) {
        mine[k - w->def_first] = 3;
        continue;
      }
      if ((d->kind == 0xfb || d->kind == 0xfa) && d->half == 2 && w->half) {
        w->upper = d->kind == 0xfb ? 1 : 2;
        continue;
      }
      if (d->kind == 0xff || d->kind == 0xfe || (d->half == 0) != !w->half) {
        return 0;
      }
      mine[k - w->def_first] = d->half == w->half;
      any = 1;
    }
  }
  return any;
}

static int rv_pl_all_seen(const RvPlWalk *w, unsigned char *mine,
                          int param) {
  size_t i;
  size_t k;
  for (i = 0; i < w->count; i++) {
    const RiscvItem *it = &w->e->items[w->first + i];
    if (rv_pl_mine(w, it)) {
      mine[(size_t)it->dbg - 1 - w->def_first] = 2;
    }
  }
  for (k = 0; k < w->def_count; k++) {
    if (mine[k] == 1 &&
        (param >= 0 || !w->p->debug_defs[w->def_first + k].optional)) {
      return 0;
    }
    mine[k] = mine[k] ? 1 : 0;
  }
  return 1;
}

static int rv_pl_half_entry(const RvProgram *p, const RvFnInfo *info,
                            size_t k, const int *sizes, int half, int upper,
                            RvPlState *entry) {
  RiscvArgSpec specs[64];
  RiscvArgLocation locs[64];
  const RiscvArgLocation *at;
  size_t count = info->fn->parameter_count;
  size_t i;
  if (count > 64) {
    return 0;
  }
  for (i = 0; i < count; i++) {
    specs[i].size = sizes[i];
    specs[i].alignment = sizes[i];
    specs[i].is_variadic = 0;
  }
  if (!riscv_compute_arg_layout(p->abi, specs, (int)count, locs, NULL)) {
    return 0;
  }
  at = &locs[k];
  memset(entry, 0, sizeof(*entry));
  entry->sp_known = 1;
  if (at->by_reference) {
    return 0;
  }
  if (half == 2 && upper) {
    entry->zero = upper == 1;
    return upper == 1;
  }
  if (at->kind == RISCV_ARG_ON_STACK) {
    entry->slots[0] = at->stack_offset + (half == 2 ? 4 : 0);
    entry->slot_count = 1;
    return 1;
  }
  if (half == 2 && at->kind == RISCV_ARG_SPLIT_REGISTER_STACK) {
    entry->slots[0] = at->stack_offset;
    entry->slot_count = 1;
    return 1;
  }
  if (half == 2 && at->kind == RISCV_ARG_IN_REGISTER_PAIR) {
    entry->regs = at->reg_high > 0 && at->reg_high < 32
                      ? 1u << at->reg_high
                      : 0;
    return entry->regs != 0;
  }
  if (half == 2 || at->reg <= 0 || at->reg >= 32) {
    return 0;
  }
  entry->regs = 1u << at->reg;
  return 1;
}

static int rv_pl_half_setup(RvPlWalk *w, const char *name, int param,
                            int stable, unsigned char *mine) {
  size_t k;
  int any;
  w->mine = mine;
  any = rv_pl_defs(w, name, mine);
  if (!any) {
    for (k = w->def_first; k < w->def_first + w->def_count; k++) {
      const RvDebugDef *d = &w->p->debug_defs[k];
      if (d->length == strlen(name) &&
          strncmp(d->name, name, d->length) == 0 && d->kind != 0xfa &&
          d->kind != 0xfb) {
        return 0;
      }
    }
    return param >= 0 && stable;
  }
  return rv_pl_all_seen(w, mine, param);
}

static int rv_pl_tagged_at(const RvPlWalk *w, size_t def, size_t *at) {
  size_t i;
  for (i = 0; i < w->count; i++) {
    if (w->e->items[w->first + i].dbg == (int)def + 1) {
      *at = i;
      return 1;
    }
  }
  return 0;
}

static int rv_pl_partner(const RvPlWalk *w, size_t i, size_t *at) {
  const RvProgram *p = w->p;
  size_t def = (size_t)w->e->items[w->first + i].dbg - 1;
  size_t other = w->half == 1 ? def + 1 : def - 1;
  if (w->half == 1 && other < p->debug_def_count &&
      (p->debug_defs[other].kind == 0xfd ||
       p->debug_defs[other].kind == 0xfc)) {
    *at = i;
    return 1;
  }
  if ((w->half == 2 && def == 0) || other >= p->debug_def_count ||
      p->debug_defs[other].half != 3 - w->half ||
      p->debug_defs[other].name != p->debug_defs[def].name) {
    return 0;
  }
  return rv_pl_tagged_at(w, other, at);
}

static int rv_pl_window(const RvPlWalk *w, size_t a, size_t b,
                        unsigned char *hide) {
  size_t lo = a < b ? a : b;
  size_t hi = a < b ? b : a;
  size_t k;
  for (k = lo; k < hi; k++) {
    if (rv_pl_breaks(&w->e->items[w->first + k])) {
      return 0;
    }
  }
  for (k = lo + 1; k <= hi; k++) {
    hide[k] = 1;
  }
  return 1;
}

static int rv_pl_mixed(const RvPlWalk *w, unsigned char *hide) {
  size_t i;
  for (i = 0; i < w->count; i++) {
    size_t at;
    if (!rv_pl_mine(w, &w->e->items[w->first + i])) {
      continue;
    }
    if (!rv_pl_partner(w, i, &at) || !rv_pl_window(w, i, at, hide)) {
      return 0;
    }
  }
  return 1;
}

static int rv_pl_half_expr(const RvPlWalk *w, size_t i, int prefer,
                           unsigned char *expr) {
  const RiscvItem *it = &w->e->items[w->first + i];
  RvPlState s = w->in[i];
  int size;
  if (w->hide[i]) {
    return 0;
  }
  if (!s.top && rv_pl_is_call(it)) {
    rv_pl_kind(w, it, &s);
  }
  s.fregs = 0;
  size = rv_pl_expr(&s, prefer, expr);
  if (!size && !s.top && s.zero) {
    expr[size++] = 0x30;
    expr[size++] = 0x9f;
  }
  if (size) {
    expr[size++] = 0x93;
    expr[size++] = 0x04;
  }
  return size;
}

static int rv_pl_pair_ranges(const RvPlWalk *lo, const RvPlWalk *hi,
                             const unsigned char *mixed, RvDwarfVariable *v,
                             size_t base) {
  size_t i;
  int prefer[2] = {-1, -1};
  for (i = 0; i < lo->count; i++) {
    const RiscvItem *it = &lo->e->items[lo->first + i];
    unsigned char expr[28];
    int a;
    int b = 0;
    if (!it->size || it->offset < base) {
      continue;
    }
    a = mixed[i] ? 0 : rv_pl_half_expr(lo, i, prefer[0], expr);
    if (a) {
      b = rv_pl_half_expr(hi, i, prefer[1], expr + a);
    }
    prefer[0] = a == 3 ? expr[0] - 0x50 : -1;
    prefer[1] = b == 3 ? expr[a] - 0x50 : -1;
    if (a && b && !rv_pl_append(v, it->offset - base,
                                it->offset - base + it->size, expr, a + b)) {
      return 0;
    }
  }
  v->located = v->range_count != 0;
  return 1;
}

static int rv_pl_half_solve(RvPlWalk *w, const RvFnInfo *info, int param,
                            const int *sizes, unsigned char *mixed) {
  RvPlState entry;
  if (param < 0 || !sizes ||
      !rv_pl_half_entry(w->p, info, (size_t)param, sizes, w->half,
                        w->upper, &entry)) {
    memset(&entry, 0, sizeof(entry));
    entry.sp_known = 1;
  }
  w->in = calloc(w->count, sizeof(*w->in));
  if (!w->in || !rv_pl_hiding(w)) {
    return -1;
  }
  if (!rv_pl_mixed(w, mixed)) {
    return 0;
  }
  rv_pl_solve(w, &entry);
  return 1;
}

static int rv_pl_owner_upper(const RvProgram *p, const RvFnInfo *info,
                             const char *name) {
  size_t length = strlen(name);
  size_t group = (size_t)-1;
  size_t k;
  int found = -1;
  int here = 0;
  for (k = 0; k <= p->debug_def_count; k++) {
    const RvDebugDef *d = k < p->debug_def_count ? &p->debug_defs[k] : NULL;
    if (d && d->owner != info) {
      continue;
    }
    if (!d || d->group != group) {
      if (group != (size_t)-1 && found >= 0 && found != here) {
        return 2;
      }
      if (group != (size_t)-1) {
        found = here;
      }
      if (!d) {
        break;
      }
      group = d->group;
      here = 0;
    }
    if (d->half == 2 && d->length == length &&
        strncmp(d->name, name, length) == 0 &&
        (d->kind == 0xfa || d->kind == 0xfb)) {
      here = d->kind == 0xfb ? 1 : 2;
    }
  }
  return found < 0 ? 2 : found;
}

static int rv_pl_pair(const RvProgram *p, const RvFnInfo *info,
                      const char *name, int param, const int *sizes,
                      uint64_t bytes, RvDwarfVariable *v, int pair) {
  RvPlWalk w[2];
  unsigned char *mine[2] = {NULL, NULL};
  unsigned char *mixed = NULL;
  size_t base;
  size_t last;
  int done[2] = {0, 0};
  int ok = 1;
  int h;
  memset(w, 0, sizeof(w));
  w[0].p = p;
  w[0].e = p->e;
  w[0].size = 4;
  w[0].first = p->e->label_item[info->label];
  base = p->e->items[w[0].first].offset;
  last = w[0].first;
  while (last < p->e->item_count && p->e->items[last].offset < base + bytes) {
    last++;
  }
  w[0].count = last - w[0].first;
  if (!w[0].count || !rv_pl_usable(&w[0])) {
    return 1;
  }
  if (!rv_pl_group(&w[0], info)) {
    w[0].def_first = p->debug_def_count;
    w[0].def_count = 0;
    w[0].upper = rv_pl_owner_upper(p, info, name);
  }
  w[1] = w[0];
  w[0].half = 1;
  w[1].half = 2;
  mixed = calloc(w[0].count, 1);
  for (h = 0; ok && mixed && h < 2; h++) {
    mine[h] = calloc(w[h].def_count + 1, 1);
    if (!mine[h]) {
      ok = 0;
    } else if (rv_pl_half_setup(&w[h], name, param, pair == 2, mine[h])) {
      done[h] = rv_pl_half_solve(&w[h], info, param, sizes, mixed);
      ok = done[h] >= 0;
    }
  }
  if (ok && mixed && done[0] == 1 && done[1] == 1) {
    ok = rv_pl_pair_ranges(&w[0], &w[1], mixed, v, base);
  }
  ok = ok && mixed;
  for (h = 0; h < 2; h++) {
    free(w[h].in);
    free(w[h].hide);
    free(mine[h]);
  }
  free(mixed);
  return ok;
}

int rv_image_tracked(const RvProgram *p, const RvFnInfo *info,
                     const char *name, int param, const int *sizes, int size,
                     uint64_t bytes, RvDwarfVariable *v, int pair) {
  RvPlWalk w;
  RvPlState entry;
  size_t base;
  size_t last;
  unsigned char *mine;
  int ok = 1;
  if (!p->debug_locals || !p->debug_defs || info->label < 0 ||
      info->label >= p->e->label_count) {
    return 1;
  }
  if (pair) {
    return rv_pl_pair(p, info, name, param, sizes, bytes, v, pair);
  }
  memset(&w, 0, sizeof(w));
  w.p = p;
  w.e = p->e;
  w.size = size;
  w.fonly = size > p->xlen / 8;
  w.first = p->e->label_item[info->label];
  base = p->e->items[w.first].offset;
  last = w.first;
  while (last < p->e->item_count && p->e->items[last].offset < base + bytes) {
    last++;
  }
  w.count = last - w.first;
  if (!rv_pl_group(&w, info)) {
    return 1;
  }
  mine = calloc(w.def_count, 1);
  if (!mine) {
    return 0;
  }
  w.mine = mine;
  if (!rv_pl_defs(&w, name, mine) || !w.count || !rv_pl_usable(&w) ||
      !rv_pl_all_seen(&w, mine, param)) {
    free(mine);
    return 1;
  }
  if (param < 0 || !sizes || !rv_pl_entry(p, info, (size_t)param, sizes,
                                          &entry)) {
    memset(&entry, 0, sizeof(entry));
    entry.sp_known = 1;
  }
  w.in = calloc(w.count, sizeof(*w.in));
  if (w.in && rv_pl_hiding(&w)) {
    rv_pl_solve(&w, &entry);
    ok = rv_pl_ranges(&w, v, base);
  } else {
    ok = 0;
  }
  free(w.in);
  free(w.hide);
  free(mine);
  return ok;
}

static int rv_pl_object_def(const RvPlWalk *w, const char *name,
                            unsigned char *mine) {
  const RvProgram *p = w->p;
  size_t length = strlen(name);
  size_t k;
  int found = 0;
  for (k = w->def_first; k < w->def_first + w->def_count; k++) {
    const RvDebugDef *d = &p->debug_defs[k];
    mine[k - w->def_first] = 0;
    if (d->length == length && strncmp(d->name, name, length) == 0) {
      if (d->kind != 0xfe || found) {
        return 0;
      }
      mine[k - w->def_first] = 1;
      found = 1;
    }
  }
  return found;
}

static int rv_pl_frame_at(const RvPlWalk *w, int64_t *at) {
  size_t i;
  int known = 0;
  for (i = 0; i < w->count; i++) {
    const RiscvItem *it = &w->e->items[w->first + i];
    const RvPlState *s = &w->in[i];
    int64_t here;
    if (!rv_pl_mine(w, it)) {
      continue;
    }
    if (s->top || !s->sp_known) {
      return 0;
    }
    here = s->sp + it->inst.imm;
    if (known && here != *at) {
      return 0;
    }
    *at = here;
    known = 1;
  }
  return known;
}

static int rv_pl_passed(RvPlWalk *w, RvDwarfVariable *v, size_t base,
                        int64_t at) {
  unsigned char expr[12];
  int n = 1;
  int64_t off = at;
  size_t i;
  expr[0] = 0x91;
  do {
    unsigned char byte = (unsigned char)(off & 0x7f);
    int done;
    off >>= 7;
    done = (off == 0 && !(byte & 0x40)) || (off == -1 && (byte & 0x40));
    expr[n++] = done ? byte : (unsigned char)(byte | 0x80);
    if (done) {
      break;
    }
  } while (n < 11);
  for (i = 0; i < w->count; i++) {
    const RiscvItem *it = &w->e->items[w->first + i];
    const RvPlState *s = &w->in[i];
    if (!it->size || it->offset < base || s->top || !rv_pl_is_call(it) ||
        !(s->regs & (0xffu << 10))) {
      continue;
    }
    if (!rv_pl_append(v, it->offset - base, it->offset - base + it->size,
                      expr, n)) {
      return 0;
    }
  }
  v->located = v->range_count != 0;
  return 1;
}

int rv_image_object(const RvProgram *p, const RvFnInfo *info,
                    const char *name, uint64_t bytes, RvDwarfVariable *v) {
  RvPlWalk w;
  RvPlState entry;
  size_t base;
  size_t last;
  unsigned char *mine;
  int64_t at = 0;
  int ok = 1;
  if (!p->debug_locals || !p->debug_defs || info->label < 0 ||
      info->label >= p->e->label_count) {
    return 1;
  }
  memset(&w, 0, sizeof(w));
  w.p = p;
  w.e = p->e;
  w.size = p->xlen / 8;
  w.first = p->e->label_item[info->label];
  base = p->e->items[w.first].offset;
  last = w.first;
  while (last < p->e->item_count && p->e->items[last].offset < base + bytes) {
    last++;
  }
  w.count = last - w.first;
  if (!rv_pl_group(&w, info)) {
    return 1;
  }
  mine = calloc(w.def_count, 1);
  if (!mine) {
    return 0;
  }
  w.mine = mine;
  if (!rv_pl_object_def(&w, name, mine) || !w.count ||
      !rv_pl_usable(&w)) {
    free(mine);
    return 1;
  }
  memset(&entry, 0, sizeof(entry));
  entry.sp_known = 1;
  w.in = calloc(w.count, sizeof(*w.in));
  if (w.in) {
    rv_pl_solve(&w, &entry);
    ok = !rv_pl_frame_at(&w, &at) || rv_pl_passed(&w, v, base, at);
  } else {
    ok = 0;
  }
  free(w.in);
  free(mine);
  return ok;
}
