#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_mir_prog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int rm_fold_reg(const RmFunc *m, int reg) {
  return rm_is_vreg(reg) ? m->color[reg - RM_VREG0] : reg;
}

static int rm_fold_text(const char *a, const char *b) {
  if (!a || !b) {
    return a == b;
  }
  return strcmp(a, b) == 0;
}

static int rm_fold_string(const IROperand *a, const IROperand *b) {
  size_t la;
  if (!a || !b) {
    return a == b;
  }
  if (a->kind != b->kind || !a->name || !b->name) {
    return a == b;
  }
  la = ir_operand_string_length(a);
  return la == ir_operand_string_length(b) &&
         memcmp(a->name, b->name, la) == 0;
}

static int rm_fold_inst(const RmFunc *ma, const RmInst *a, const RmFunc *mb,
                        const RmInst *b) {
  return a->kind == b->kind && a->op == b->op && a->flags == b->flags &&
         a->width == b->width && a->obj == b->obj && a->imm == b->imm &&
         a->use_mask == b->use_mask && a->def_mask == b->def_mask &&
         rm_fold_reg(ma, a->rd) == rm_fold_reg(mb, b->rd) &&
         rm_fold_reg(ma, a->rs1) == rm_fold_reg(mb, b->rs1) &&
         rm_fold_reg(ma, a->rs2) == rm_fold_reg(mb, b->rs2) &&
         rm_fold_text(a->sym, b->sym) && rm_fold_string(a->str, b->str);
}

static int rm_fold_objects(const RmFunc *a, const RmFunc *b) {
  int i;
  if (a->nobj != b->nobj || a->outgoing != b->outgoing ||
      a->nlabel != b->nlabel || a->count != b->count || a->xlen != b->xlen) {
    return 0;
  }
  for (i = 0; i < a->nobj; i++) {
    if (a->objs[i].size != b->objs[i].size ||
        a->objs[i].align != b->objs[i].align ||
        a->objs[i].offset != b->objs[i].offset ||
        a->objs[i].kind != b->objs[i].kind) {
      return 0;
    }
  }
  return 1;
}

static int rm_fold_frames(const RmFrame *a, const RmFrame *b) {
  int r;
  if (a->frame != b->frame || a->ra_offset != b->ra_offset ||
      a->calls != b->calls || a->saved != b->saved ||
      a->routine != b->routine || a->routine_area != b->routine_area ||
      a->push != b->push) {
    return 0;
  }
  for (r = 0; r < 32; r++) {
    if (((a->saved >> r) & 1u) && a->save_offset[r] != b->save_offset[r]) {
      return 0;
    }
  }
  return 1;
}

static int rm_fold_same(const RmPrepared *a, const RmPrepared *b) {
  int i;
  if (!rm_fold_objects(&a->m, &b->m) || !rm_fold_frames(&a->fr, &b->fr)) {
    return 0;
  }
  for (i = 0; i < a->m.count; i++) {
    if (!rm_fold_inst(&a->m, &a->m.code[i], &b->m, &b->m.code[i])) {
      return 0;
    }
  }
  return 1;
}

static uint64_t rm_fold_hash(const RmPrepared *s) {
  uint64_t h = 1469598103934665603ull;
  int i;
  h = (h ^ (uint64_t)s->m.count) * 1099511628211ull;
  h = (h ^ (uint64_t)s->fr.frame) * 1099511628211ull;
  for (i = 0; i < s->m.count; i++) {
    const RmInst *in = &s->m.code[i];
    h = (h ^ ((uint64_t)in->kind << 8 | in->op)) * 1099511628211ull;
    h = (h ^ (uint64_t)in->imm) * 1099511628211ull;
    h = (h ^ (uint64_t)(unsigned)rm_fold_reg(&s->m, in->rd)) *
        1099511628211ull;
  }
  return h;
}

static int rm_fold_candidate(const RvProgram *p, const RmProgram *prog,
                             size_t i) {
  return prog->fns[i].state == RM_PREP_READY && prog->internal &&
         prog->internal[i] && p->fns[i].label >= 0;
}

int rm_fold_identical(RvProgram *p, RmProgram *prog) {
  uint64_t *hash = malloc((prog->count + 1) * sizeof(uint64_t));
  size_t i;
  size_t j;
  int folded = 0;
  if (!hash) {
    return 0;
  }
  for (i = 0; i < prog->count; i++) {
    hash[i] = rm_fold_candidate(p, prog, i) ? rm_fold_hash(&prog->fns[i]) : 0;
  }
  for (j = 0; j < prog->count; j++) {
    for (i = 0; hash[j] && i < j; i++) {
      if (hash[i] == hash[j] && prog->fns[i].state == RM_PREP_READY &&
          rm_fold_candidate(p, prog, i) &&
          rm_fold_same(&prog->fns[i], &prog->fns[j])) {
        prog->fns[j].state = RM_PREP_ALIAS;
        prog->fns[j].alias = i;
        folded++;
        break;
      }
    }
  }
  free(hash);
  {
    long long count = folded;
    rv_fact(p->mir_report > 0, RV_FACT_FOLD, NULL, NULL, &count, 1,
            "riscv-fold identical=%d\n", folded);
  }
  return 1;
}

int rm_fold_bind(RvProgram *p, RmProgram *prog, size_t canonical) {
  size_t j;
  for (j = 0; j < prog->count; j++) {
    if (prog->fns[j].state == RM_PREP_ALIAS &&
        prog->fns[j].alias == canonical &&
        !riscv_bind_label(p->e, p->fns[j].label)) {
      return 0;
    }
  }
  return 1;
}
