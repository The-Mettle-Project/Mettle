#include "codegen/binary/riscv_explain.h"

#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_mir_objective.h"
#include "ir/optimizer/ir_optimize_explain_internal.h"

#include <stdio.h>
#include <string.h>

#define RV_WHY_DIM ir_explain_style(IR_EXPLAIN_STYLE_DIM)
#define RV_WHY_RESET ir_explain_style(IR_EXPLAIN_STYLE_RESET)
#define RV_WHY_MAX 64

static const char *rv_why_objective(long long objective) {
  return objective == RM_OBJECTIVE_SIZE    ? "size"
         : objective == RM_OBJECTIVE_SPEED ? "speed"
                                           : "balanced";
}

static void rv_why_line(const char *label, const char *text) {
  ir_explain_emit("      %s\\_ %s: %s%s\n", RV_WHY_DIM, label, text,
                  RV_WHY_RESET);
}

static int rv_why_family(const char *what, char *out, size_t size) {
  if (strncmp(what, "unroll", 6) == 0) {
    snprintf(out, size, "unroll");
  } else {
    snprintf(out, size, "%s", what);
  }
  return 1;
}

static void rv_why_at(const RvFact *f, char *at, size_t size) {
  if (f->v[0] > 0) {
    snprintf(at, size, " at line %lld", f->v[0]);
  } else {
    snprintf(at, size, " in this function");
  }
}

static void rv_why_where(const RvFact *f, char *out, size_t size) {
  const char *what = f->text;
  char at[40];
  rv_why_at(f, at, sizeof(at));
  if (strcmp(what, "states") == 0) {
    snprintf(out, size, "thread the state switch%s", at);
  } else if (strcmp(what, "spans") == 0) {
    snprintf(out, size, "fuse the range tests%s into one compare", at);
  } else if (strcmp(what, "split") == 0) {
    snprintf(out, size, "split the loop%s where its index crosses a bound",
             at);
  } else {
    snprintf(out, size, "unroll the loop%s %s", at, what + 7);
  }
}

static void rv_why_did_phrase(const RvFact *f, char *out, size_t size) {
  const char *what = f->text;
  char at[40];
  rv_why_at(f, at, sizeof(at));
  if (strcmp(what, "states") == 0) {
    snprintf(out, size, "threaded the state switch%s", at);
  } else if (strcmp(what, "spans") == 0) {
    snprintf(out, size, "fused the range tests%s into one compare", at);
  } else if (strcmp(what, "split") == 0) {
    snprintf(out, size, "split the loop%s where its index crosses a bound",
             at);
  } else {
    snprintf(out, size, "unrolled the loop%s %s", at, what + 7);
  }
}

static double rv_why_share(const RvFact *f) {
  return f->v[3] > 0 ? 100.0 * (double)(f->v[3] - f->v[4]) / (double)f->v[3]
                     : 0.0;
}

static void rv_why_trade_text(const RvFact *f) {
  char what[200];
  char text[400];
  long long more = f->v[2] - f->v[1];
  rv_why_where(f, what, sizeof(what));
  if (f->v[5]) {
    rv_why_did_phrase(f, what, sizeof(what));
    snprintf(text, sizeof(text), "%s: %lld bytes %s, %.0f%% fewer cycles in "
                                 "this function",
             what, more < 0 ? -more : more, more < 0 ? "fewer" : "more",
             rv_why_share(f));
    rv_why_line("did", text);
    return;
  }
  if (more <= 0) {
    snprintf(text, sizeof(text),
             "did not %s: it would save %lld bytes and %.0f%% of the cycles "
             "in this function, less than the margin the pass asks for",
             what, -more, rv_why_share(f));
  } else {
    snprintf(text, sizeof(text),
             "did not %s: it would cost %lld more bytes for %.0f%% fewer "
             "cycles in this function; declined at the %s objective",
             what, more, rv_why_share(f), rv_why_objective(f->v[7]));
  }
  rv_why_line("declined", text);
  if (f->v[6] && f->v[7] != RM_OBJECTIVE_SPEED) {
    rv_why_line("fix", "build with --objective speed");
  }
}

static int rv_why_same(const RvFact *a, const RvFact *b) {
  char x[40];
  char y[40];
  rv_why_family(a->text, x, sizeof(x));
  rv_why_family(b->text, y, sizeof(y));
  return a->kind == b->kind && a->v[0] == b->v[0] && strcmp(x, y) == 0;
}

static int rv_why_better(const RvFact *f, const RvFact *held) {
  if (f->kind != RV_FACT_TRADE) {
    return 1;
  }
  if (f->v[5] != held->v[5]) {
    return f->v[5] > held->v[5];
  }
  return (f->v[3] - f->v[4]) > (held->v[3] - held->v[4]);
}

static int rv_why_wanted(const RvFact *f, const char *fn, int winner) {
  if (!f->fn || strcmp(f->fn, fn) != 0 || !rv_fact_group_live(f, winner) ||
      !f->text) {
    return 0;
  }
  if (f->kind == RV_FACT_TRADE) {
    return f->v[5] || (f->v[3] - f->v[4]) * 100 >= f->v[3];
  }
  if (f->kind == RV_FACT_DID && strcmp(f->text, "zero") == 0) {
    return f->v[1] > 0;
  }
  return f->kind == RV_FACT_DID || f->kind == RV_FACT_DECLINED;
}

static size_t rv_why_collect(const char *fn, int winner,
                             const RvFact **out) {
  size_t n = 0;
  size_t i;
  for (i = 0; i < rv_fact_count(); i++) {
    const RvFact *f = rv_fact_at(i);
    size_t k;
    int merged = 0;
    if (!rv_why_wanted(f, fn, winner)) {
      continue;
    }
    for (k = 0; k < n && !merged; k++) {
      if (rv_why_same(out[k], f)) {
        merged = 1;
        if (rv_why_better(f, out[k])) {
          out[k] = f;
        }
      }
    }
    if (!merged && n < RV_WHY_MAX) {
      out[n++] = f;
    }
  }
  return n;
}

static int rv_why_done_at(const RvFact *const *all, size_t n, long long line,
                          const char *family) {
  size_t k;
  for (k = 0; k < n; k++) {
    if (all[k]->kind == RV_FACT_DID && all[k]->v[0] == line &&
        strncmp(all[k]->text, family, strlen(family)) == 0) {
      return 1;
    }
  }
  return 0;
}

static void rv_why_table_text(const RvFact *f) {
  char text[400];
  snprintf(text, sizeof(text),
           "%s the switch at line %lld (%lld cases)%s: a table takes %lld "
           "bytes and about %lld cycles, the compares %lld bytes and about "
           "%lld cycles%s%s",
           f->kind == RV_FACT_DID ? "turned" : "kept", f->v[0], f->v[1],
           f->kind == RV_FACT_DID ? " into a table lookup"
                                  : " as a chain of compares",
           f->v[4], f->v[5], f->v[2], f->v[3],
           f->kind == RV_FACT_DID ? "" : "; declined at the ",
           f->kind == RV_FACT_DID ? "" : rv_why_objective(f->v[7]));
  rv_why_line(f->kind == RV_FACT_DID ? "did" : "declined", text);
  if (f->kind == RV_FACT_DECLINED && f->v[5] < f->v[3] &&
      f->v[7] != RM_OBJECTIVE_SPEED) {
    rv_why_line("fix", "build with --objective speed");
  } else if (f->kind == RV_FACT_DECLINED && f->v[4] < f->v[2] &&
             f->v[7] != RM_OBJECTIVE_SIZE) {
    rv_why_line("fix", "build with --objective size");
  }
}

static void rv_why_did_text(const RvFact *f) {
  char text[300];
  char at[40];
  rv_why_at(f, at, sizeof(at));
  if (strcmp(f->text, "table") == 0) {
    rv_why_table_text(f);
    return;
  }
  if (strcmp(f->text, "divide") == 0) {
    snprintf(text, sizeof(text), "divided by the constant %lld%s "
                                 "with a multiply and shifts",
             f->v[1], at);
  } else if (strcmp(f->text, "zero") == 0) {
    snprintf(text, sizeof(text), "removed %lld zero fill%s of local records "
                                 "that are written before they are read",
             f->v[1], f->v[1] == 1 ? "" : "s");
  } else if (strcmp(f->text, "constant") == 0) {
    snprintf(text, sizeof(text), "held the constant %lld in a register "
                                 "across the loop%s",
             f->v[1], at);
  } else {
    snprintf(text, sizeof(text), "kept the value stored%s in a "
                                 "register across its loop",
             at);
  }
  rv_why_line("did", text);
}

static void rv_why_declined_text(const RvFact *f) {
  char text[300];
  char at[40];
  rv_why_at(f, at, sizeof(at));
  const char *fix = NULL;
  if (strcmp(f->text, "table") == 0) {
    rv_why_table_text(f);
    return;
  }
  if (strcmp(f->text, "divide-loop") == 0) {
    snprintf(text, sizeof(text), "kept the division by %lld%s as "
                                 "a divide instruction: it is outside every "
                                 "loop, and the balanced objective keeps the "
                                 "shorter code there",
             f->v[1], at);
    fix = "build with --objective speed";
  } else if (strcmp(f->text, "divide-size") == 0) {
    snprintf(text, sizeof(text), "kept the division by %lld%s as "
                                 "a divide instruction: --objective size "
                                 "keeps the shorter code",
             f->v[1], at);
  } else if (strcmp(f->text, "constant-register") == 0) {
    snprintf(text, sizeof(text), "did not hold the constant %lld"
                                 "%s in a register across the loop: no "
                                 "saved register is free",
             f->v[1], at);
  } else if (strcmp(f->text, "constant-price") == 0) {
    snprintf(text, sizeof(text), "did not hold the constant %lld"
                                 "%s in a register across the loop: the "
                                 "register it needs costs more than the "
                                 "loads it saves",
             f->v[1], at);
  } else if (strcmp(f->text, "promote-alias") == 0) {
    snprintf(text, sizeof(text), "did not keep the value stored"
                                 "%s in a register across its loop: "
                                 "another load, store or call in the loop "
                                 "may reach the same memory",
             at);
    fix = "copy the value into a local before the loop and store it back "
          "after it";
  } else {
    snprintf(text, sizeof(text), "did not keep the value stored"
                                 "%s in a register across its loop: the "
                                 "loop may not run, and loading the value "
                                 "before it is not known to be safe",
             at);
  }
  rv_why_line("declined", text);
  if (fix) {
    rv_why_line("fix", fix);
  }
}

void riscv_explain_reasons(const char *fn, int winner) {
  const RvFact *all[RV_WHY_MAX];
  size_t n = rv_why_collect(fn, winner, all);
  size_t k;
  for (k = 0; k < n; k++) {
    const RvFact *f = all[k];
    if (f->kind == RV_FACT_TRADE) {
      rv_why_trade_text(f);
    } else if (f->kind == RV_FACT_DID) {
      rv_why_did_text(f);
    } else if (!rv_why_done_at(all, n, f->v[0],
                               strncmp(f->text, "constant", 8) == 0 ? "constant"
                               : strncmp(f->text, "divide", 6) == 0 ? "divide"
                               : strcmp(f->text, "table") == 0      ? "table"
                                                               : "promote")) {
      rv_why_declined_text(f);
    }
  }
}

void riscv_explain_reasons_json(const char *fn, int winner) {
  const RvFact *all[RV_WHY_MAX];
  size_t n = rv_why_collect(fn, winner, all);
  size_t k;
  ir_explain_json_raw(",\"rewrites\":[");
  for (k = 0; k < n; k++) {
    const RvFact *f = all[k];
    const char *verdict = f->kind == RV_FACT_DID        ? "taken"
                          : f->kind == RV_FACT_DECLINED ? "declined"
                          : f->v[5]                     ? "taken"
                                                        : "declined";
    ir_explain_json_raw("%s{\"rewrite\":", k ? "," : "");
    ir_explain_json_str(f->text);
    ir_explain_json_raw(",\"line\":%lld,\"verdict\":\"%s\"", f->v[0],
                        verdict);
    if (f->kind == RV_FACT_TRADE) {
      ir_explain_json_raw(",\"bytesBefore\":%lld,\"bytesAfter\":%lld,"
                          "\"weightBefore\":%lld,\"weightAfter\":%lld,"
                          "\"takenAtSpeed\":%s",
                          f->v[1], f->v[2], f->v[3], f->v[4],
                          f->v[6] ? "true" : "false");
    } else if (strncmp(f->text, "constant", 8) == 0 ||
               strncmp(f->text, "divide", 6) == 0) {
      ir_explain_json_raw(",\"constant\":%lld", f->v[1]);
    } else if (strcmp(f->text, "table") == 0) {
      ir_explain_json_raw(",\"cases\":%lld,\"chainBytes\":%lld,"
                          "\"chainCycles\":%lld,\"tableBytes\":%lld,"
                          "\"tableCycles\":%lld",
                          f->v[1], f->v[2], f->v[3], f->v[4], f->v[5]);
    } else if (strcmp(f->text, "zero") == 0) {
      ir_explain_json_raw(",\"removed\":%lld,\"kept\":%lld", f->v[1],
                          f->v[2]);
    }
    ir_explain_json_raw("}");
  }
  ir_explain_json_raw("]");
}

void riscv_explain_saves(const char *fn, int routine) {
  const RvFact *f = rv_fact_find(RV_FACT_SAVE_TRADE, fn);
  char text[300];
  if (!f || routine || f->v[4] || f->v[1] >= f->v[0]) {
    return;
  }
  snprintf(text, sizeof(text),
           "did not save registers through the shared save routine: it "
           "would save %lld bytes and add %lld cycles a call; declined at "
           "the %s objective",
           f->v[0] - f->v[1], (f->v[3] + 512) / 1024,
           rv_why_objective(rm_objective()));
  rv_why_line("declined", text);
  rv_why_line("fix", "build with --objective size");
}

void riscv_explain_loops(const char *fn, const char *core) {
  size_t i;
  for (i = 0; i < rv_fact_count(); i++) {
    const RvFact *f = rv_fact_at(i);
    char text[200];
    if (f->kind != RV_FACT_LOOP || !f->fn || strcmp(f->fn, fn) != 0) {
      continue;
    }
    if (f->v[0] > 0) {
      snprintf(text, sizeof(text), "line %lld: %lld instructions, %lld "
                                   "cycles an iteration on the %s core",
               f->v[0], f->v[3], f->v[4], core);
    } else {
      snprintf(text, sizeof(text), "%lld instructions, %lld cycles an "
                                   "iteration on the %s core",
               f->v[3], f->v[4], core);
    }
    rv_why_line("loop", text);
  }
}

void riscv_explain_loops_json(const char *fn, long long start) {
  size_t i;
  int first = 1;
  ir_explain_json_raw(",\"loopCycles\":[");
  for (i = 0; i < rv_fact_count(); i++) {
    const RvFact *f = rv_fact_at(i);
    if (f->kind != RV_FACT_LOOP || !f->fn || strcmp(f->fn, fn) != 0) {
      continue;
    }
    ir_explain_json_raw("%s{\"line\":%lld,\"start\":%lld,\"end\":%lld,"
                        "\"instructions\":%lld,\"cycles\":%lld}",
                        first ? "" : ",", f->v[0], f->v[1] - start,
                        f->v[2] - start, f->v[3], f->v[4]);
    first = 0;
  }
  ir_explain_json_raw("]");
}

void riscv_explain_program_notes(void) {
  const RvFact *bulk = rv_fact_find(RV_FACT_DECLINED, "");
  if (bulk && bulk->text && strcmp(bulk->text, "bulk") == 0 &&
      bulk->v[1] * 100 > bulk->v[2] * bulk->v[3]) {
    ir_explain_emit("  copy and fill loops: %lld stay loops; calling the "
                    "shared copy or fill routine would add %lld bytes to "
                    "%lld bytes of code, more than %lld%%. Build with "
                    "--objective speed to take it\n",
                    bulk->v[0], bulk->v[1], bulk->v[2], bulk->v[3]);
  }
  if (rm_objective() == RM_OBJECTIVE_SIZE) {
    ir_explain_emit(
        "  --objective size: a plain build also builds the image "
        "three more ways (balanced, balanced without the IR "
        "optimizer, balanced without state threading) and keeps the "
        "smallest; this report describes the first way\n");
  }
}
