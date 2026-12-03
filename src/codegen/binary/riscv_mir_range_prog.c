#include "codegen/binary/riscv_mir_range.h"

#include "codegen/binary/riscv_mir_opt.h"
#include "codegen/binary/riscv_mir_prog.h"

#include <stdlib.h>

#define RM_SINGLE_PARAMS 64

static int rm_ranges_callee(const RvProgram *p, const IRInstruction *in) {
  RvFnInfo *info;
  if (in->op != IR_OP_CALL || !in->text) {
    return -1;
  }
  info = rv_find_fn(p, in->text);
  return info && info->reachable && info->fn ? (int)(info - p->fns) : -1;
}

static int rm_ranges_index(const RvProgram *p, const RmProgram *prog,
                           const char *name) {
  RvFnInfo *info = prog && prog->range_param && name ? rv_find_fn(p, name)
                                                     : NULL;
  return info ? (int)(info - p->fns) : -1;
}

RmRange rm_program_param(const RvProgram *p, const char *name, int k) {
  const RmProgram *prog = rm_program(p);
  int i = rm_ranges_index(p, prog, name);
  if (i < 0 || !prog->internal[i] || prog->range_sites[i] == 0 ||
      prog->range_seen[i] != prog->range_sites[i] || k < 0 ||
      k >= prog->range_start[i + 1] - prog->range_start[i]) {
    return rm_range_full();
  }
  return prog->range_param[prog->range_start[i] + k];
}

RmRange rm_program_result(const RvProgram *p, const char *name) {
  const RmProgram *prog = rm_program(p);
  int i = rm_ranges_index(p, prog, name);
  if (i < 0) {
    return rm_range_full();
  }
  return prog->range_result[i];
}

void rm_program_note_single(const RvProgram *p, const char *name, int k) {
  RmProgram *prog = rm_program(p);
  RvFnInfo *info = prog && prog->param_single && name ? rv_find_fn(p, name)
                                                      : NULL;
  if (info && k >= 0 && k < RM_SINGLE_PARAMS) {
    prog->param_single[info - p->fns] |= (uint64_t)1 << k;
  }
}

int rm_param_single(const RvProgram *p, const char *callee, int k) {
  const RmProgram *prog = rm_program(p);
  RvFnInfo *info = prog && prog->param_single && callee
                       ? rv_find_fn(p, callee)
                       : NULL;
  if (!info || !info->mir_done || k < 0 || k >= RM_SINGLE_PARAMS) {
    return 0;
  }
  return prog->internal[info - p->fns] &&
         ((prog->param_single[info - p->fns] >> k) & 1u);
}

static void rm_ranges_harvest(const RvProgram *p, RmProgram *prog,
                              const IRFunction *fn, const RmRanges *ranges) {
  int next = 0;
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    int callee = rm_ranges_callee(p, in);
    int first = next;
    int count;
    int k;
    if (in->op == IR_OP_CALL) {
      next += (int)in->argument_count;
    }
    if (callee < 0) {
      continue;
    }
    prog->range_seen[callee]++;
    count = prog->range_start[callee + 1] - prog->range_start[callee];
    for (k = 0; k < count; k++) {
      RmRange *slot = &prog->range_param[prog->range_start[callee] + k];
      RmRange r = rm_range_full();
      if (ranges && ranges->args && (int)in->argument_count == count &&
          first + k < ranges->arg_count &&
          ranges->args[first + k].at == (int)i &&
          ranges->args[first + k].k == k) {
        r = ranges->args[first + k].range;
      }
      *slot = rm_range_join(*slot, r);
    }
  }
}

static void rm_ranges_visit(RvProgram *p, RmProgram *prog, size_t f,
                            int harvest) {
  RvFnInfo *info = &p->fns[f];
  RmFunc base;
  RmSel *s = NULL;
  const RmRanges *ranges;
  if (rm_init(&base)) {
    base.xlen = p->xlen;
    s = rm_sel_create(p, info, &base);
  }
  ranges = s ? s->ranges : NULL;
  if (ranges && !rm_range_empty(ranges->result)) {
    prog->range_result[f] =
        rm_range_meet(prog->range_result[f], ranges->result);
  }
  if (harvest) {
    rm_ranges_harvest(p, prog, info->fn, ranges);
  }
  if (s) {
    rm_sel_destroy(s);
  }
  rm_free(&base);
}

static int rm_ranges_tables(RvProgram *p, RmProgram *prog) {
  size_t n = p->fn_count;
  int total = 0;
  size_t f;
  size_t i;
  int k;
  prog->range_start = calloc(n + 2, sizeof(int));
  prog->range_result = malloc((n + 1) * sizeof(RmRange));
  prog->range_sites = calloc(n + 1, sizeof(int));
  prog->range_seen = calloc(n + 1, sizeof(int));
  if (!prog->range_start || !prog->range_result || !prog->range_sites ||
      !prog->range_seen) {
    return 0;
  }
  for (f = 0; f < n; f++) {
    const IRFunction *fn = p->fns[f].fn;
    prog->range_start[f] = total;
    prog->range_result[f] = rm_range_full();
    total += fn ? (int)fn->parameter_count : 0;
    for (i = 0; fn && p->fns[f].reachable && i < fn->instruction_count;
         i++) {
      int callee = rm_ranges_callee(p, &fn->instructions[i]);
      if (callee >= 0) {
        prog->range_sites[callee]++;
      }
    }
  }
  prog->range_start[n] = total;
  prog->range_param = malloc(((size_t)total + 1) * sizeof(RmRange));
  for (k = 0; prog->range_param && k < total; k++) {
    prog->range_param[k] = rm_range_none();
  }
  return prog->range_param != NULL;
}

void rm_ranges_program(RvProgram *p, RmProgram *prog, const size_t *order,
                       size_t n) {
  size_t k;
  prog->param_single = calloc(p->fn_count + 1, sizeof(uint64_t));
  if (p->xlen != 32 || rm_pass_skipped("ranges") ||
      rm_pass_skipped("program")) {
    return;
  }
  if (!rm_ranges_tables(p, prog)) {
    free(prog->range_param);
    prog->range_param = NULL;
    return;
  }
  p->mir_ranging = 1;
  for (k = 0; k < n; k++) {
    rm_ranges_visit(p, prog, order[k], 0);
  }
  for (k = n; k-- > 0;) {
    rm_ranges_visit(p, prog, order[k], 1);
  }
  p->mir_ranging = 0;
}

void rm_ranges_program_free(RmProgram *prog) {
  free(prog->range_param);
  free(prog->range_start);
  free(prog->range_result);
  free(prog->range_sites);
  free(prog->range_seen);
  free(prog->param_single);
}
