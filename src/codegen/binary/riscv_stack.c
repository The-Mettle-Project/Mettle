#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_stack.h"
#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RS_TRAP_CYCLES 2

typedef struct {
  int64_t depth;
  int bounded;
  int present;
  size_t root;
  char why[RS_WHY];
} RsNeed;

typedef struct {
  RsNeed main;
  RsNeed irq;
  int64_t need;
  int bounded;
  int main_reset;
} RsSummary;

static void rs_free(RsCtx *c) {
  free(c->fns);
  free(c->by_name);
  free(c->names);
  free(c->path);
  free(c->path_flat);
  free(c->roots);
  free(c->seen);
}

static void rs_root_result(RsCtx *c, RsRoot *r) {
  if (r->thread) {
    rs_thread_result(c, r);
    return;
  }
  if (r->item == c->fns[r->fn].start) {
    r->res = *rs_fn_result(c, r->fn);
  } else {
    rs_entry_result(c, r->fn, r->item, &r->res);
  }
  if (r->kind != RS_ROOT_IRQ) {
    return;
  }
  if (r->item == c->fns[r->fn].start) {
    r->cyc = *rs_fn_cycles(c, r->fn);
  } else {
    rs_entry_cycles(c, r->fn, r->item, &r->cyc);
  }
  r->cyc.cycles += RS_TRAP_CYCLES;
  if (r->res.irq_on[0] && r->res.bounded) {
    r->res.bounded = 0;
    snprintf(r->res.why, sizeof(r->res.why),
             "the handler turns interrupts on at %s, so it may nest",
             r->res.irq_on);
  }
}

static void rs_seed(RsCtx *c, const char *entry) {
  size_t fn = rs_fn_by_name(c, entry);
  size_t i;
  if (fn != RS_NO_FN) {
    rs_add_root(c, RS_ROOT_ENTRY, fn, c->fns[fn].start);
  }
  for (i = 0; i < c->fn_count; i++) {
    if (c->fns[i].interrupt && c->fns[i].start < c->fns[i].end) {
      rs_add_root(c, RS_ROOT_IRQ, i, c->fns[i].start);
    }
  }
}

static void rs_need_add(RsNeed *n, const RsRoot *r, size_t index) {
  if (!r->res.bounded && n->bounded) {
    n->bounded = 0;
    snprintf(n->why, sizeof(n->why), "%s", r->res.why);
  }
  if (!n->present || r->res.depth > n->depth) {
    n->depth = r->res.depth;
    n->root = index;
  }
  n->present = 1;
}

static void rs_summarize(const RsCtx *c, RsSummary *s) {
  size_t i;
  int has_main = 0;
  memset(s, 0, sizeof(*s));
  s->main.bounded = 1;
  s->irq.bounded = 1;
  for (i = 0; i < c->root_count; i++) {
    has_main |= c->roots[i].kind == RS_ROOT_MAIN;
  }
  for (i = 0; i < c->root_count; i++) {
    const RsRoot *r = &c->roots[i];
    if (r->kind == RS_ROOT_IRQ) {
      rs_need_add(&s->irq, r, i);
    } else if (r->kind == (has_main ? RS_ROOT_MAIN : RS_ROOT_ENTRY)) {
      rs_need_add(&s->main, r, i);
    }
  }
  s->main_reset = has_main;
  s->need = s->main.depth + s->irq.depth;
  s->bounded = s->main.bounded && s->irq.bounded;
}

static void rs_chain(const RsCtx *c, const RsResult *r, FILE *out) {
  size_t fn = r->deep;
  int hops = 0;
  while (fn != RS_NO_FN && hops < 16) {
    fprintf(out, "%s%s", hops ? " -> " : ": ",
            rs_name(c->fns[fn].name));
    fn = c->fns[fn].res.deep;
    hops++;
  }
  if (fn != RS_NO_FN) {
    fprintf(out, " -> ...");
  }
}

static const char *rs_kind_name(RsRootKind kind) {
  switch (kind) {
  case RS_ROOT_MAIN:
    return "main";
  case RS_ROOT_IRQ:
    return "interrupt";
  case RS_ROOT_HART:
    return riscv_ecall_linux() ? "thread" : "hart";
  default:
    return "entry";
  }
}

static void rs_report_root(const RsCtx *c, const RsRoot *r, FILE *out) {
  char where[96];
  rs_where(c, r->item, where, sizeof(where));
  if (r->thread) {
    snprintf(where, sizeof(where), "%s",
             r->entry == RS_NO_FN ? "?" : rs_name(c->fns[r->entry].name));
  }
  fprintf(out, "stack: %s %s %lld bytes", rs_kind_name(r->kind), where,
          (long long)r->res.depth);
  if (!r->res.bounded) {
    fprintf(out, " known, unbounded: %s", r->res.why);
  }
  if (r->thread && r->stack_known) {
    fprintf(out, "; stack %lld bytes", (long long)r->stack);
  }
  if (r->kind == RS_ROOT_IRQ && !r->res.returns) {
    fprintf(out, "; never returns");
  } else if (r->kind == RS_ROOT_IRQ) {
    if (r->cyc.bounded) {
      fprintf(out, "; %lld cycles", (long long)r->cyc.cycles);
    } else {
      fprintf(out, "; cycles unbounded: %s", r->cyc.why);
    }
  }
  rs_chain(c, &r->res, out);
  fputc('\n', out);
}

static void rs_report(RsCtx *c, const RsSummary *s, const FlatLayout *layout,
                      uint64_t sized, FILE *out) {
  size_t i;
  int64_t worst;
  for (i = 0; i < c->root_count; i++) {
    if (c->roots[i].kind != RS_ROOT_ENTRY || !s->main_reset) {
      rs_report_root(c, &c->roots[i], out);
    }
  }
  rs_windows(c, out, &worst);
  if (!s->bounded) {
    fprintf(out, "stack: need unbounded: %s\n",
            s->main.bounded ? s->irq.why : s->main.why);
  } else {
    fprintf(out, "stack: need %lld bytes (main %lld + interrupt %lld)\n",
            (long long)s->need, (long long)s->main.depth,
            (long long)s->irq.depth);
  }
  if (layout->has_ram) {
    fprintf(out, "stack: board stack %llu bytes, %s %llu\n",
            (unsigned long long)layout->stack_size,
            sized != layout->stack_size ? "sized to" : "kept at",
            (unsigned long long)sized);
  }
}

static uint64_t rs_sized(const RsSummary *s, const FlatLayout *layout) {
  uint64_t want = (uint64_t)(s->need + 15) & ~(uint64_t)15;
  if (!layout->has_ram || !s->bounded || rm_pass_skipped("stacks")) {
    return layout->stack_size;
  }
  if (want < 16) {
    want = 16;
  }
  return want < layout->stack_size ? want : layout->stack_size;
}

static void rs_chain_text(const RsCtx *c, const RsSummary *s, char *out,
                          size_t size) {
  size_t fn = s->main.present ? c->roots[s->main.root].res.deep : RS_NO_FN;
  size_t used = 0;
  int hops = 0;
  out[0] = 0;
  while (fn != RS_NO_FN && hops < 12) {
    const char *name = rs_name(c->fns[fn].name);
    size_t need = strlen(name) + (hops ? 4 : 0);
    if (used + need + 8 > size) {
      snprintf(out + used, size - used, "%s...", hops ? " -> " : "");
      return;
    }
    used += (size_t)snprintf(out + used, size - used, "%s%s",
                             hops ? " -> " : "", name);
    fn = c->fns[fn].res.deep;
    hops++;
  }
  if (hops == 12 && fn != RS_NO_FN && used + 8 <= size) {
    snprintf(out + used, size - used, " -> ...");
  }
}

static void rs_fact(const RsCtx *c, const RsSummary *s,
                    const FlatLayout *layout, uint64_t sized) {
  char chain[160];
  long long v[7];
  if (!rv_fact_wanted(0)) {
    return;
  }
  rs_chain_text(c, s, chain, sizeof(chain));
  v[0] = s->bounded;
  v[1] = (long long)s->need;
  v[2] = (long long)s->main.depth;
  v[3] = (long long)s->irq.depth;
  v[4] = layout->has_ram;
  v[5] = (long long)layout->stack_size;
  v[6] = (long long)sized;
  rv_fact(0, RV_FACT_STACK, NULL,
          s->bounded ? chain : (s->main.bounded ? s->irq.why : s->main.why),
          v, 7, NULL);
}

static int rs_check_threads(const RsCtx *c, const FlatLayout *layout,
                            char *error, size_t capacity) {
  size_t i;
  for (i = 0; i < c->root_count; i++) {
    const RsRoot *r = &c->roots[i];
    const char *name =
        r->entry == RS_NO_FN ? "?" : rs_name(c->fns[r->entry].name);
    if (!r->thread) {
      continue;
    }
    if (r->res.bounded && r->stack_known && r->res.depth > r->stack) {
      snprintf(error, capacity,
               "the thread that starts in %s needs %lld bytes of stack and "
               "the thread runtime gives it %lld",
               name, (long long)r->res.depth, (long long)r->stack);
      return 0;
    }
    if (!r->res.bounded && layout->stack_check) {
      snprintf(error, capacity,
               "--stack-check: the stack of the thread that starts in %s has "
               "no bound: %s",
               name, r->res.why);
      return 0;
    }
  }
  return 1;
}

static int rs_check(const RsCtx *c, const RsSummary *s,
                    const FlatLayout *layout, char *error,
                    size_t capacity) {
  char chain[160];
  if (!rs_check_threads(c, layout, error, capacity)) {
    return 0;
  }
  if (s->bounded && layout->has_ram &&
      (uint64_t)s->need > layout->stack_size) {
    rs_chain_text(c, s, chain, sizeof(chain));
    snprintf(error, capacity,
             "the stack needs %lld bytes (main %lld through %s, an interrupt "
             "%lld) and the board gives %llu",
             (long long)s->need, (long long)s->main.depth, chain,
             (long long)s->irq.depth, (unsigned long long)layout->stack_size);
    return 0;
  }
  if (!s->bounded && layout->stack_check) {
    snprintf(error, capacity,
             "--stack-check: the stack has no bound: %s; known depth %lld "
             "bytes",
             s->main.bounded ? s->irq.why : s->main.why, (long long)s->need);
    return 0;
  }
  return 1;
}

static int rs_write_map(RsCtx *c, const RsSummary *s,
                        const FlatLayout *layout, uint64_t sized) {
  FILE *f;
  if (!layout->stack_map) {
    return 1;
  }
  f = fopen(layout->stack_map, "w");
  if (!f) {
    return 0;
  }
  rs_report(c, s, layout, sized, f);
  return fclose(f) == 0;
}

static int rs_wanted(const RvProgram *p, const FlatLayout *layout) {
  return layout->has_ram || layout->stack_map || layout->stack_check ||
         rv_fact_wanted(p->mir_report != 0);
}

int riscv_stack_analyze(RvProgram *p, size_t text, size_t base,
                        FlatLayout *layout, char *error,
                        size_t error_capacity) {
  RsCtx c;
  RsSummary s;
  size_t i;
  uint64_t sized;
  int ok;
  if (!rs_wanted(p, layout)) {
    return 1;
  }
  memset(&c, 0, sizeof(c));
  c.p = p;
  c.e = p->e;
  c.text = text;
  c.thread_main = RS_NO_FN;
  c.thread_entry = RS_NO_FN;
  ok = rs_build(&c, base);
  if (ok) {
    rs_seed(&c, rv_find_fn(p, "_start") ? "_start" : "main");
    rs_seed_threads(&c);
    for (i = 0; i < c.root_count && !c.failed; i++) {
      rs_root_result(&c, &c.roots[i]);
    }
    ok = !c.failed;
  }
  if (!ok) {
    rs_free(&c);
    snprintf(error, error_capacity, "out of memory measuring the stack");
    return 0;
  }
  rs_summarize(&c, &s);
  sized = rs_sized(&s, layout);
  if (p->mir_report) {
    rs_report(&c, &s, layout, sized, stderr);
  }
  rs_fact(&c, &s, layout, sized);
  ok = rs_write_map(&c, &s, layout, sized);
  if (!ok) {
    snprintf(error, error_capacity, "cannot write the stack map '%s'",
             layout->stack_map);
  } else {
    ok = rs_check(&c, &s, layout, error, error_capacity);
  }
  if (ok) {
    layout->stack_size = sized;
  }
  rs_free(&c);
  return ok;
}
