#include "codegen/binary/riscv_mir_prog.h"

#include <stdio.h>
#include <string.h>

static int rm_color_of(const RmFunc *m, int reg) {
  if (!rm_is_vreg(reg)) {
    return reg;
  }
  return m->color[reg - RM_VREG0];
}

static uint32_t rm_written(const RmFunc *m, int *calls) {
  uint32_t written = 0;
  int i;
  *calls = 0;
  for (i = 0; i < m->count; i++) {
    int regs[40];
    int n = rm_defs(&m->code[i], regs);
    int k;
    if (m->code[i].kind == RM_CALL && !(m->code[i].flags & RM_F_TAIL) &&
        !rm_keep_part(&m->code[i]) &&
        (!(m->code[i].flags & RM_F_ASM) ||
         (m->code[i].def_mask & (1u << RISCV_RA)))) {
      *calls = 1;
    }
    for (k = 0; k < n; k++) {
      int c = rm_color_of(m, regs[k]);
      if (c >= 0 && c < 32) {
        written |= 1u << c;
      }
    }
  }
  return written;
}

static uint32_t rm_callee_saved_part(uint32_t written) {
  uint32_t saved = 0;
  int r;
  for (r = 0; r < 32; r++) {
    if (((written >> r) & 1u) && r != RISCV_SP &&
        riscv_reg_is_callee_saved(r)) {
      saved |= 1u << r;
    }
  }
  return saved;
}

#define RM_PLACE_SORTED 512

static void rm_object_uses(const RmFunc *m, int64_t *uses) {
  int i;
  for (i = 0; i < m->count; i++) {
    int o = m->code[i].obj;
    if (m->code[i].kind != RM_LABEL && m->code[i].kind != RM_JUMP &&
        m->code[i].kind != RM_BRANCH && m->code[i].kind != RM_TABLE &&
        o >= 0 && o < m->nobj) {
      uses[o]++;
    }
  }
}

static int rm_denser(const RmFunc *m, const int64_t *uses, int a, int b) {
  int64_t sa = m->objs[a].size > 0 ? m->objs[a].size : 1;
  int64_t sb = m->objs[b].size > 0 ? m->objs[b].size : 1;
  return uses[a] * sb > uses[b] * sa;
}

static int rm_object_order(const RmFunc *m, int *order) {
  int64_t uses[RM_PLACE_SORTED];
  int n = 0;
  int i;
  if (m->nobj > RM_PLACE_SORTED) {
    return 0;
  }
  memset(uses, 0, sizeof(uses));
  rm_object_uses(m, uses);
  for (i = 0; i < m->nobj; i++) {
    int j = n++;
    if (m->objs[i].kind == RM_OBJ_INCOMING) {
      n--;
      continue;
    }
    while (j > 0 && rm_denser(m, uses, i, order[j - 1])) {
      order[j] = order[j - 1];
      j--;
    }
    order[j] = i;
  }
  return n;
}

static int rm_place_objects(RmFunc *m, int cursor) {
  int order[RM_PLACE_SORTED];
  int n = rm_object_order(m, order);
  int i;
  if (m->nobj > RM_PLACE_SORTED) {
    for (i = 0; i < m->nobj; i++) {
      if (m->objs[i].kind != RM_OBJ_INCOMING) {
        RmObj *o = &m->objs[i];
        cursor = rv_round(cursor, o->align);
        o->offset = cursor;
        cursor += o->size;
      }
    }
    return cursor;
  }
  for (i = 0; i < n; i++) {
    RmObj *o = &m->objs[order[i]];
    cursor = rv_round(cursor, o->align);
    o->offset = cursor;
    cursor += o->size;
  }
  return cursor;
}

static int rm_handler_layout(RmFunc *m, RmFrame *fr, int word) {
  uint32_t written = rm_handler_written(m, &fr->calls);
  int cursor = rv_round(rm_place_objects(m, m->outgoing), word);
  int r;
  fr->handler = 1;
  fr->ra_offset = -1;
  fr->saved = (written | m->handler_extra) &
              ~((1u << RISCV_ZERO) | (1u << RISCV_SP) | m->handler_free);
  fr->fsaved = rm_handler_fwritten(m) | m->handler_fcalls;
  for (r = 0; r < 32; r++) {
    if ((fr->saved >> r) & 1u) {
      fr->save_offset[r] = cursor;
      cursor += word;
    }
  }
  for (r = 0; r < 32; r++) {
    if ((fr->fsaved >> r) & 1u) {
      fr->fsave_offset[r] = cursor;
      cursor += 4;
    }
  }
  fr->frame = rv_round(cursor, 16);
  return 1;
}

int rm_frame_layout(RmFunc *m, RmFrame *fr, int word) {
  uint32_t written;
  int cursor;
  int r;
  memset(fr, 0, sizeof(*fr));
  if (m->handler) {
    return rm_handler_layout(m, fr, word);
  }
  written = rm_written(m, &fr->calls);
  fr->saved = rm_callee_saved_part(written);
  cursor = rm_place_objects(m, m->outgoing);
  cursor = rv_round(cursor, word);
  for (r = 0; r < 32; r++) {
    if ((fr->saved >> r) & 1u) {
      fr->save_offset[r] = cursor;
      cursor += word;
    }
  }
  fr->ra_offset = -1;
  if (fr->calls) {
    fr->ra_offset = cursor;
    cursor += word;
  }
  fr->frame = rv_round(cursor, 16);
  for (r = 0; r < m->nobj; r++) {
    if (m->objs[r].kind == RM_OBJ_INCOMING) {
      m->objs[r].offset = fr->frame;
    }
  }
  return 1;
}

static void rm_frame_inst(RmInst *in, RiscvOp op, int rd, int rs1, int rs2,
                          int64_t imm) {
  memset(in, 0, sizeof(*in));
  in->kind = RM_OP;
  in->op = (unsigned char)op;
  in->rd = rd;
  in->rs1 = rs1;
  in->rs2 = rs2;
  in->obj = RM_NONE;
  in->imm = imm;
}

static int rm_saves(const RmFrame *fr, int word, int restore, RmInst *out,
                    int n) {
  RiscvOp op;
  int r;
  if (restore) {
    op = word == 8 ? RISCV_OP_LD : RISCV_OP_LW;
  } else {
    op = word == 8 ? RISCV_OP_SD : RISCV_OP_SW;
  }
  if (fr->ra_offset >= 0) {
    rm_frame_inst(&out[n++], op, restore ? RISCV_RA : RM_NONE, RISCV_SP,
                  restore ? RM_NONE : RISCV_RA, fr->ra_offset);
  }
  for (r = 0; r < 32; r++) {
    if ((fr->saved >> r) & 1u) {
      rm_frame_inst(&out[n++], op, restore ? r : RM_NONE, RISCV_SP,
                    restore ? RM_NONE : r, fr->save_offset[r]);
    }
  }
  op = restore ? RISCV_OP_FLW : RISCV_OP_FSW;
  for (r = 0; r < 32; r++) {
    if ((fr->fsaved >> r) & 1u) {
      rm_frame_inst(&out[n++], op, restore ? 32 + r : RM_NONE, RISCV_SP,
                    restore ? RM_NONE : 32 + r, fr->fsave_offset[r]);
    }
  }
  return n;
}

static const int rm_saved_order[12] = {
    RISCV_S0, RISCV_S1, RISCV_S2, RISCV_S3, RISCV_S4,  RISCV_S5,
    RISCV_S6, RISCV_S7, RISCV_S8, RISCV_S9, RISCV_S10, RISCV_S11};

int rm_saved_prefix(const RmFrame *fr) {
  int k;
  int need = 0;
  for (k = 0; k < 12; k++) {
    if ((fr->saved >> rm_saved_order[k]) & 1u) {
      need = k + 1;
    }
  }
  return need;
}

int rm_frame_routine(RmFunc *m, RmFrame *fr, int word, int k, int area) {
  int body;
  int i;
  rm_frame_layout(m, fr, word);
  body = rv_round(rm_place_objects(m, m->outgoing), 16);
  fr->frame = body + area;
  fr->routine = k;
  fr->routine_area = area;
  fr->ra_offset = fr->frame - word;
  fr->saved = 0;
  for (i = 0; i < k; i++) {
    fr->saved |= 1u << rm_saved_order[i];
    fr->save_offset[rm_saved_order[i]] = fr->frame - (i + 2) * word;
  }
  for (i = 0; i < m->nobj; i++) {
    if (m->objs[i].kind == RM_OBJ_INCOMING) {
      m->objs[i].offset = fr->frame;
    }
  }
  return 1;
}

int rm_routine_list(int word, int count, int area, int restore,
                    RmInst *out) {
  RiscvOp op = restore ? (word == 8 ? RISCV_OP_LD : RISCV_OP_LW)
                       : (word == 8 ? RISCV_OP_SD : RISCV_OP_SW);
  int n = 0;
  int i;
  for (i = count - 1; i >= 0; i--) {
    int r = rm_saved_order[i];
    rm_frame_inst(&out[n++], op, restore ? r : RM_NONE, RISCV_SP,
                  restore ? RM_NONE : r, area - (i + 2) * word);
  }
  if (restore) {
    rm_frame_inst(&out[n++], op, RISCV_RA, RISCV_SP, RM_NONE, area - word);
    rm_frame_inst(&out[n++], RISCV_OP_ADDI, RISCV_SP, RISCV_SP, RM_NONE, area);
  }
  rm_frame_inst(&out[n++], RISCV_OP_JALR, RISCV_ZERO, RISCV_RA, RM_NONE, 0);
  return n;
}

static int rm_push_count(int k) { return k == 11 ? 12 : k; }

static int rm_push_area(int word, int k) {
  return rv_round((rm_push_count(k) + 1) * word, 16);
}

int rm_frame_push(RmFunc *m, RmFrame *fr, int word, int k) {
  int count = rm_push_count(k);
  int area = rm_push_area(word, k);
  int body;
  int i;
  rm_frame_layout(m, fr, word);
  body = rv_round(rm_place_objects(m, m->outgoing), 16);
  fr->frame = body + area;
  fr->push = count + 1;
  fr->ra_offset = fr->frame - (count + 1) * word;
  fr->saved = 0;
  for (i = 0; i < count; i++) {
    fr->saved |= 1u << rm_saved_order[i];
    fr->save_offset[rm_saved_order[i]] = fr->frame - (count - i) * word;
  }
  for (i = 0; i < m->nobj; i++) {
    if (m->objs[i].kind == RM_OBJ_INCOMING) {
      m->objs[i].offset = fr->frame;
    }
  }
  return 1;
}

void rm_frame_redo(RmFunc *m, RmFrame *fr, int word) {
  if (fr->push > 0) {
    rm_frame_push(m, fr, word, fr->push - 1);
  } else if (fr->routine > 0) {
    rm_frame_routine(m, fr, word, fr->routine, fr->routine_area);
  } else {
    rm_frame_layout(m, fr, word);
  }
}

static int rm_push_rlist(const RmFrame *fr) {
  return fr->push - 1 == 12 ? 15 : 3 + fr->push;
}

static int rm_push_adjust(const RmFrame *fr, int word) {
  int area = rm_push_area(word, fr->push - 1);
  int extra = fr->frame - area;
  return area + (extra > 48 ? 48 : extra);
}

static int rm_push_prologue(const RmFrame *fr, int word, RmInst *out) {
  int n = 0;
  int adjust = rm_push_adjust(fr, word);
  rm_frame_inst(&out[n++], RISCV_OP_CM_PUSH, rm_push_rlist(fr), RM_NONE,
                RM_NONE,
                -(int64_t)adjust);
  if (fr->frame > adjust) {
    rm_frame_inst(&out[n++], RISCV_OP_ADDI, RISCV_SP, RISCV_SP, RM_NONE,
                  -(int64_t)(fr->frame - adjust));
  }
  return n;
}

static int rm_push_epilogue(const RmFrame *fr, int word, RmInst *out) {
  int n = 0;
  int adjust = rm_push_adjust(fr, word);
  if (fr->frame > adjust) {
    rm_frame_inst(&out[n++], RISCV_OP_ADDI, RISCV_SP, RISCV_SP, RM_NONE,
                  fr->frame - adjust);
  }
  rm_frame_inst(&out[n++], RISCV_OP_CM_POPRET, rm_push_rlist(fr), RM_NONE,
                RM_NONE, adjust);
  return n;
}

static int rm_routine_prologue(const RmFrame *fr, int word, RmInst *out) {
  int n = 0;
  int area = fr->routine_area;
  rm_frame_inst(&out[n++], RISCV_OP_ADDI, RISCV_SP, RISCV_SP, RM_NONE, -area);
  rm_frame_inst(&out[n++], word == 8 ? RISCV_OP_SD : RISCV_OP_SW, RM_NONE,
                RISCV_SP, RISCV_RA, area - word);
  rm_frame_inst(&out[n], RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0);
  out[n].kind = RM_CALL;
  out[n++].obj = fr->routine;
  if (fr->frame > area) {
    rm_frame_inst(&out[n++], RISCV_OP_ADDI, RISCV_SP, RISCV_SP, RM_NONE,
                  -(int64_t)(fr->frame - area));
  }
  return n;
}

static int rm_routine_epilogue(const RmFrame *fr, RmInst *out) {
  int n = 0;
  if (fr->frame > fr->routine_area) {
    rm_frame_inst(&out[n++], RISCV_OP_ADDI, RISCV_SP, RISCV_SP, RM_NONE,
                  fr->frame - fr->routine_area);
  }
  rm_frame_inst(&out[n], RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0);
  out[n].kind = RM_JUMP;
  out[n++].obj = fr->routine;
  return n;
}

int rm_prologue(const RmFrame *fr, int word, RmInst *out) {
  int n = 0;
  if (fr->push > 0) {
    return rm_push_prologue(fr, word, out);
  }
  if (fr->routine > 0) {
    return rm_routine_prologue(fr, word, out);
  }
  if (fr->frame == 0) {
    return 0;
  }
  rm_frame_inst(&out[n++], RISCV_OP_ADDI, RISCV_SP, RISCV_SP, RM_NONE,
                -(int64_t)fr->frame);
  return rm_saves(fr, word, 0, out, n);
}

int rm_epilogue(const RmFrame *fr, int word, RmInst *out) {
  int n = 0;
  if (fr->push > 0) {
    return rm_push_epilogue(fr, word, out);
  }
  if (fr->routine > 0) {
    return rm_routine_epilogue(fr, out);
  }
  if (fr->frame != 0) {
    n = rm_saves(fr, word, 1, out, 0);
    rm_frame_inst(&out[n++], RISCV_OP_ADDI, RISCV_SP, RISCV_SP, RM_NONE,
                  fr->frame);
  }
  if (fr->handler) {
    rm_frame_inst(&out[n++], riscv_trap_return_op(), RM_NONE, RM_NONE, RM_NONE,
                  0);
    return n;
  }
  rm_frame_inst(&out[n++], RISCV_OP_JALR, RISCV_ZERO, RISCV_RA, RM_NONE, 0);
  return n;
}

static uint32_t rm_push_list(int rlist) {
  uint32_t list = 1u << RISCV_RA;
  int i;
  for (i = 0; i < 12 && i < (rlist == 15 ? 12 : rlist - 4); i++) {
    list |= 1u << rm_saved_order[i];
  }
  return list;
}

static uint32_t rm_restored(const RmInst *code, int n, int *sp_back) {
  uint32_t restored = 0;
  int i;
  *sp_back = 0;
  for (i = 0; i < n; i++) {
    const RmInst *in = &code[i];
    if (in->op == RISCV_OP_LD || in->op == RISCV_OP_LW) {
      restored |= 1u << in->rd;
    }
    if (in->op == RISCV_OP_CM_POP || in->op == RISCV_OP_CM_POPRET) {
      restored |= rm_push_list(in->rd);
      *sp_back += (int)in->imm;
    }
    if (in->op == RISCV_OP_ADDI && in->rd == RISCV_SP) {
      *sp_back += (int)in->imm;
    }
  }
  return restored;
}

static int rm_pushed_down(const RmInst *code, int n) {
  int down = 0;
  int i;
  for (i = 0; i < n; i++) {
    if (code[i].op == RISCV_OP_CM_PUSH ||
        (code[i].op == RISCV_OP_ADDI && code[i].rd == RISCV_SP)) {
      down -= (int)code[i].imm;
    }
  }
  return down;
}

int rm_frame_check(const RmFunc *m, const RmFrame *fr, char *why,
                   size_t why_size) {
  RmInst pro[80];
  RmInst epi[80];
  int calls = 0;
  int sp_back = 0;
  uint32_t need = rm_callee_saved_part(
      m->handler ? rm_handler_written(m, &calls) & ~m->handler_free
                 : rm_written(m, &calls));
  int word = m->xlen == 32 ? 4 : 8;
  int np = rm_prologue(fr, word, pro);
  int ne = rm_epilogue(fr, word, epi);
  uint32_t restored = rm_restored(epi, ne, &sp_back);
  if (calls) {
    need |= 1u << RISCV_RA;
  }
  if (need & ~restored) {
    snprintf(why, why_size, "registers %08x are written but not restored",
             (unsigned)(need & ~restored));
    return 0;
  }
  if (rm_pushed_down(pro, np) != sp_back || sp_back != fr->frame) {
    snprintf(why, why_size, "the epilogue moves sp by %d, the prologue by %d",
             sp_back, rm_pushed_down(pro, np));
    return 0;
  }
  return 1;
}
