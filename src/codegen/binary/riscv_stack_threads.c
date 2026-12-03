#include "codegen/binary/riscv_stack.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  const char *name;
  int start;
  int size;
  int public_name;
} RsSpawn;

static const RsSpawn rs_spawns[] = {
    {"CreateThread", 2, 1, 1},
    {"mettle_thread_create", 2, 1, 1},
    {"mettle_linux_thread_create", 2, 1, 1},
    {"pthread_create", 2, -1, 1},
    {"mettle_linux_pthread_create", 2, -1, 1},
    {"mettle_linux_thread_spawn", 0, 3, 0},
};

static const RsSpawn *rs_spawn_of(const IRInstruction *in) {
  size_t k;
  if (in->op != IR_OP_CALL || !in->text) {
    return NULL;
  }
  for (k = 0; k < sizeof(rs_spawns) / sizeof(rs_spawns[0]); k++) {
    if (strcmp(in->text, rs_spawns[k].name) == 0 &&
        (size_t)rs_spawns[k].start < in->argument_count &&
        (rs_spawns[k].size < 0 ||
         (size_t)rs_spawns[k].size < in->argument_count)) {
      return &rs_spawns[k];
    }
  }
  return NULL;
}

static const IROperand *rs_source(const IRFunction *fn, size_t at,
                                  const IROperand *op) {
  int hops;
  for (hops = 0; hops < 8 && op->kind == IR_OPERAND_TEMP && op->name;
       hops++) {
    size_t i = at;
    const IROperand *next = NULL;
    while (i > 0 && !next) {
      const IRInstruction *in = &fn->instructions[--i];
      if ((in->op == IR_OP_ADDRESS_OF || in->op == IR_OP_CAST ||
           in->op == IR_OP_ASSIGN) &&
          in->dest.name && strcmp(in->dest.name, op->name) == 0) {
        next = &in->lhs;
        at = i;
      }
    }
    if (!next) {
      return op;
    }
    op = next;
  }
  return op;
}

static int64_t rs_thread_stack(int64_t asked) {
  int64_t size = asked <= 0 ? 1048576 : asked;
  if (size < 65536) {
    size = 65536;
  }
  return (size + 4095) & ~(int64_t)4095;
}

static RsRoot *rs_thread_root(RsCtx *c, size_t main_fn, size_t entry) {
  size_t i;
  for (i = 0; i < c->root_count; i++) {
    if (c->roots[i].thread && c->roots[i].entry == entry &&
        entry != RS_NO_FN) {
      return &c->roots[i];
    }
  }
  i = c->root_count;
  if (!rs_push_root(c, RS_ROOT_HART, main_fn, c->fns[main_fn].start)) {
    return NULL;
  }
  c->roots[i].thread = 1;
  c->roots[i].entry = entry;
  c->roots[i].stack_known = 1;
  c->roots[i].stack = INT64_MAX;
  return &c->roots[i];
}

static void rs_thread_site(RsCtx *c, size_t main_fn, const IRFunction *fn,
                           size_t at, const RsSpawn *sp) {
  const IRInstruction *in = &fn->instructions[at];
  const IROperand *start = rs_source(fn, at, &in->arguments[sp->start]);
  const IROperand *size =
      sp->size < 0 ? NULL : rs_source(fn, at, &in->arguments[sp->size]);
  size_t entry = RS_NO_FN;
  RsRoot *r;
  if ((start->kind == IR_OPERAND_SYMBOL || start->kind == IR_OPERAND_TEMP) &&
      start->name) {
    entry = rs_fn_by_name(c, start->name);
  }
  if (entry == RS_NO_FN && !sp->public_name) {
    return;
  }
  r = rs_thread_root(c, main_fn, entry);
  if (!r) {
    return;
  }
  r->caller = rs_fn_by_name(c, fn->name);
  if (size && size->kind != IR_OPERAND_INT) {
    r->stack_known = 0;
  } else {
    int64_t bytes = rs_thread_stack(size ? size->int_value : 0);
    r->stack = bytes < r->stack ? bytes : r->stack;
  }
}

void rs_seed_threads(RsCtx *c) {
  size_t main_fn;
  size_t i;
  size_t k;
  if (!riscv_ecall_linux()) {
    return;
  }
  main_fn = rs_fn_by_name(c, "mettle_linux_thread_main");
  if (main_fn == RS_NO_FN) {
    return;
  }
  c->thread_main = main_fn;
  for (i = 0; i < c->p->fn_count && !c->failed; i++) {
    const IRFunction *fn = c->p->fns[i].fn;
    for (k = 0; fn && k < fn->instruction_count && !c->failed; k++) {
      const RsSpawn *sp = rs_spawn_of(&fn->instructions[k]);
      if (sp) {
        rs_thread_site(c, main_fn, fn, k, sp);
      }
    }
  }
}

void rs_thread_result(RsCtx *c, RsRoot *r) {
  if (r->entry == RS_NO_FN) {
    memset(&r->res, 0, sizeof(r->res));
    r->res.deep = RS_NO_FN;
    snprintf(r->res.why, sizeof(r->res.why),
             "%s starts a thread from a function pointer",
             r->caller == RS_NO_FN ? "a call"
                                   : rs_name(c->fns[r->caller].name));
    return;
  }
  c->thread_entry = r->entry;
  rs_entry_result(c, r->fn, r->item, &r->res);
  c->thread_entry = RS_NO_FN;
}

int rs_thread_clone(const RsCtx *c, size_t fn) {
  return riscv_ecall_linux() && c->fns[fn].name &&
         strcmp(rs_name(c->fns[fn].name), "mettle_linux_clone") == 0;
}
