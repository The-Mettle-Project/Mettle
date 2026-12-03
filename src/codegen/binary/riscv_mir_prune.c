#include "codegen/binary/riscv_mir_prog.h"
#include "common.h"

#include <stdlib.h>
#include <string.h>

static void rm_prune_asm(RvProgram *p, const RmInst *in, void *work) {
  const char *text = in->sym;
  if (!(in->flags & RM_F_ASM_BLOCK)) {
    RvFnInfo *info = rv_find_fn(p, in->sym);
    text = info ? info->asm_inline : NULL;
    if (!text) {
      rv_reach_mark(p, work, in->sym);
      return;
    }
  }
  (void)rv_mark_asm_names(p, text, rv_reach_mark, work);
}

static int rm_prune_scan(RvProgram *p, size_t index, void *work) {
  RmProgram *prog = rm_program(p);
  const RmFunc *m;
  int i;
  if (!prog || index >= prog->count ||
      prog->fns[index].state != RM_PREP_READY) {
    return 0;
  }
  m = &prog->fns[index].m;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (!in->sym) {
      continue;
    }
    if ((in->flags & RM_F_ASM_BLOCK) ||
        (in->kind == RM_CALL && (in->flags & RM_F_ASM))) {
      rm_prune_asm(p, in, work);
      continue;
    }
    rv_reach_mark(p, work, in->sym);
  }
  return 1;
}

static int rm_prune_named_outside(const RvFnInfo *info) {
  const char *file = info->fn->location.filename;
  return (info->fn->is_exported ||
          (info->symbol && info->symbol->is_exported)) &&
         !mettle_path_find(file, "/std/");
}

int rm_prune_unreached(RvProgram *p, RmProgram *prog) {
  unsigned char *was;
  size_t s;
  if (p->object || p->mir_baseline) {
    return 1;
  }
  was = malloc(p->fn_count + 1);
  if (!was) {
    return 0;
  }
  for (s = 0; s < p->fn_count; s++) {
    was[s] = (unsigned char)p->fns[s].reachable;
  }
  if (!rv_reach_code(p, rm_prune_scan)) {
    free(was);
    return 0;
  }
  for (s = 0; s < p->fn_count; s++) {
    RvFnInfo *info = &p->fns[s];
    int keep = info->reachable || info->fn->is_interrupt ||
               rm_prune_named_outside(info);
    info->reachable = was[s];
    if (keep || !was[s] || info->label < 0) {
      continue;
    }
    rm_free(&prog->fns[s].m);
    free(prog->fns[s].sites);
    memset(&prog->fns[s], 0, sizeof(prog->fns[s]));
    info->reachable = 0;
    info->label = -1;
    info->mir_done = 0;
  }
  free(was);
  return 1;
}
