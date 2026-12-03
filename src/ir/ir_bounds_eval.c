#include "ir_bounds_internal.h"
#include <stdlib.h>
#include <string.h>

static int eval_live(const BoundsEval *ev, size_t at) {
  return ev->stamps[at] == ev->current;
}

static size_t eval_slot(const BoundsEval *ev, SmtTerm t) {
  size_t at = (t * 2654435761u) & (ev->cap - 1u);
  while (eval_live(ev, at) && ev->keys[at] != t) {
    at = (at + 1u) & (ev->cap - 1u);
  }
  return at;
}

static void eval_grow(BoundsEval *ev) {
  BoundsEval old = *ev;
  ev->cap = old.cap ? old.cap * 2u : 256u;
  ev->count = 0;
  ev->current = 1;
  ev->keys = malloc(ev->cap * sizeof(SmtTerm));
  ev->vals = malloc(ev->cap * sizeof(uint64_t));
  ev->stamps = calloc(ev->cap, sizeof(uint32_t));
  for (size_t i = 0; i < old.cap; i++) {
    if (old.stamps[i] == old.current) {
      size_t at = eval_slot(ev, old.keys[i]);
      ev->keys[at] = old.keys[i];
      ev->vals[at] = old.vals[i];
      ev->stamps[at] = ev->current;
      ev->count++;
    }
  }
  free(old.keys);
  free(old.vals);
  free(old.stamps);
}

void bounds_eval_set(BoundsEval *ev, SmtTerm t, uint64_t value) {
  if ((ev->count + 1u) * 2u > ev->cap) {
    eval_grow(ev);
  }
  size_t at = eval_slot(ev, t);
  ev->count += !eval_live(ev, at);
  ev->keys[at] = t;
  ev->vals[at] = value;
  ev->stamps[at] = ev->current;
}

static int eval_get(const BoundsEval *ev, SmtTerm t, uint64_t *out) {
  if (!ev->cap) {
    return 0;
  }
  size_t at = eval_slot(ev, t);
  if (!eval_live(ev, at)) {
    return 0;
  }
  *out = ev->vals[at];
  return 1;
}

void bounds_eval_clear(BoundsEval *ev) {
  ev->count = 0;
  if (++ev->current == 0 && ev->cap) {
    memset(ev->stamps, 0, ev->cap * sizeof(uint32_t));
    ev->current = 1;
  }
}

void bounds_eval_free(BoundsEval *ev) {
  free(ev->keys);
  free(ev->vals);
  free(ev->stamps);
  memset(ev, 0, sizeof(*ev));
}

static unsigned width_of(SmtCtx *ctx, SmtTerm t) {
  SmtSort sort = smt_term_sort(ctx, t);
  return smt_sort_is_bool(ctx, sort) ? 1u : smt_sort_width(ctx, sort);
}

static uint64_t mask_of(unsigned width) {
  return width >= 64u ? ~0ull : (1ull << width) - 1u;
}

static int64_t signed_of(uint64_t v, unsigned width) {
  if (width >= 64u) {
    return (int64_t)v;
  }
  uint64_t sign = 1ull << (width - 1u);
  return (int64_t)((v ^ sign) - sign);
}

static int eval_word(SmtCtx *ctx, SmtTerm t, const uint64_t *a, unsigned aw,
                     uint64_t *out) {
  uint64_t r = 0;
  switch (smt_term_kind(ctx, t)) {
  case SMT_K_BVSDIV:
  case SMT_K_BVSREM: {
    int64_t x = signed_of(a[0], aw), y = signed_of(a[1], aw);
    if (y == 0 || (y == -1 && x == INT64_MIN)) {
      return 0;
    }
    r = (uint64_t)(smt_term_kind(ctx, t) == SMT_K_BVSDIV ? x / y : x % y);
    break;
  }
  case SMT_K_BVSHL:
    r = a[1] >= aw ? 0 : a[0] << a[1];
    break;
  case SMT_K_BVLSHR:
    r = a[1] >= aw ? 0 : a[0] >> a[1];
    break;
  case SMT_K_BVASHR: {
    int64_t x = signed_of(a[0], aw);
    r = (uint64_t)(a[1] >= aw ? (x < 0 ? -1 : 0) : x >> a[1]);
    break;
  }
  case SMT_K_CONCAT: {
    unsigned low = width_of(ctx, smt_term_arg(ctx, t, 1));
    r = (a[0] << low) | a[1];
    break;
  }
  case SMT_K_EXTRACT:
    r = a[0] >> smt_term_param(ctx, t, 1);
    break;
  case SMT_K_ZEXT:
    r = a[0];
    break;
  case SMT_K_SEXT:
    r = (uint64_t)signed_of(a[0], aw);
    break;
  case SMT_K_BVULT:
    r = a[0] < a[1];
    break;
  case SMT_K_BVULE:
    r = a[0] <= a[1];
    break;
  case SMT_K_BVSLT:
    r = signed_of(a[0], aw) < signed_of(a[1], aw);
    break;
  case SMT_K_BVSLE:
    r = signed_of(a[0], aw) <= signed_of(a[1], aw);
    break;
  default:
    return 0;
  }
  *out = r;
  return 1;
}

static int eval_node(SmtCtx *ctx, SmtTerm t, const uint64_t *a, unsigned n,
                     unsigned width, uint64_t *out) {
  uint64_t m = mask_of(width), r = 0;
  unsigned aw = n ? width_of(ctx, smt_term_arg(ctx, t, 0)) : width;
  uint64_t words[4] = {0};
  switch (smt_term_kind(ctx, t)) {
  case SMT_K_TRUE:
    r = 1;
    break;
  case SMT_K_FALSE:
    r = 0;
    break;
  case SMT_K_CONST:
    if (!smt_term_const_words(ctx, t, words)) {
      return 0;
    }
    r = words[0];
    break;
  case SMT_K_NOT:
    r = !a[0];
    break;
  case SMT_K_AND:
    r = 1;
    for (unsigned i = 0; i < n; i++) {
      r &= a[i] != 0;
    }
    break;
  case SMT_K_OR:
    for (unsigned i = 0; i < n; i++) {
      r |= a[i] != 0;
    }
    break;
  case SMT_K_XOR:
    r = (a[0] != 0) ^ (a[1] != 0);
    break;
  case SMT_K_ITE:
    r = a[0] ? a[1] : a[2];
    break;
  case SMT_K_EQ:
    r = a[0] == a[1];
    break;
  case SMT_K_BVNOT:
    r = ~a[0];
    break;
  case SMT_K_BVNEG:
    r = 0u - a[0];
    break;
  case SMT_K_BVAND:
    r = ~0ull;
    for (unsigned i = 0; i < n; i++) {
      r &= a[i];
    }
    break;
  case SMT_K_BVOR:
    for (unsigned i = 0; i < n; i++) {
      r |= a[i];
    }
    break;
  case SMT_K_BVXOR:
    for (unsigned i = 0; i < n; i++) {
      r ^= a[i];
    }
    break;
  case SMT_K_BVADD:
    for (unsigned i = 0; i < n; i++) {
      r += a[i];
    }
    break;
  case SMT_K_BVSUB:
    r = a[0] - a[1];
    break;
  case SMT_K_BVMUL:
    r = 1;
    for (unsigned i = 0; i < n; i++) {
      r *= a[i];
    }
    break;
  case SMT_K_BVUDIV:
    r = a[1] ? a[0] / a[1] : ~0ull;
    break;
  case SMT_K_BVUREM:
    r = a[1] ? a[0] % a[1] : a[0];
    break;
  default:
    if (!eval_word(ctx, t, a, aw, &r)) {
      return 0;
    }
    break;
  }
  *out = r & m;
  return 1;
}

int bounds_eval(SmtCtx *ctx, BoundsEval *ev, SmtTerm t, uint64_t *out) {
  SmtTerm *stack = NULL;
  uint64_t args[64];
  size_t depth = 0, cap = 0;
  int ok = 1;
  if (eval_get(ev, t, out)) {
    return 1;
  }
  cap = 64;
  stack = malloc(cap * sizeof(SmtTerm));
  stack[depth++] = t;
  while (depth && ok) {
    SmtTerm at = stack[depth - 1u];
    uint64_t value;
    if (eval_get(ev, at, &value)) {
      depth--;
      continue;
    }
    unsigned n = smt_term_nargs(ctx, at);
    SmtKind kind = smt_term_kind(ctx, at);
    if (!n && kind == SMT_K_VAR) {
      ok = 0;
      break;
    }
    if (kind == SMT_K_AND || kind == SMT_K_OR || kind == SMT_K_ITE) {
      SmtTerm next = 0;
      int decided = 0;
      if (kind == SMT_K_ITE) {
        SmtTerm cond = smt_term_arg(ctx, at, 0);
        if (!eval_get(ev, cond, &value)) {
          next = cond;
        } else {
          SmtTerm pick = smt_term_arg(ctx, at, value ? 1u : 2u);
          decided = eval_get(ev, pick, &value);
          next = decided ? 0 : pick;
        }
      } else {
        uint64_t stop = kind == SMT_K_OR;
        for (unsigned i = 0; i < n && !decided && !next; i++) {
          SmtTerm arg = smt_term_arg(ctx, at, i);
          if (!eval_get(ev, arg, &value)) {
            next = arg;
          } else if ((value != 0) == stop) {
            decided = 1;
            value = stop;
          }
        }
        if (!decided && !next) {
          decided = 1;
          value = !stop;
        }
      }
      if (decided) {
        bounds_eval_set(ev, at, value);
        depth--;
      } else {
        if (depth == cap) {
          cap *= 2u;
          stack = realloc(stack, cap * sizeof(SmtTerm));
        }
        stack[depth++] = next;
      }
      continue;
    }
    size_t before = depth;
    for (unsigned i = 0; i < n; i++) {
      SmtTerm arg = smt_term_arg(ctx, at, i);
      if (!eval_get(ev, arg, &value)) {
        if (depth == cap) {
          cap *= 2u;
          stack = realloc(stack, cap * sizeof(SmtTerm));
        }
        stack[depth++] = arg;
      }
    }
    if (depth != before) {
      continue;
    }
    if (n > 64u) {
      ok = 0;
      break;
    }
    for (unsigned i = 0; i < n; i++) {
      eval_get(ev, smt_term_arg(ctx, at, i), &args[i]);
    }
    ok = eval_node(ctx, at, args, n, width_of(ctx, at), &value);
    if (ok) {
      bounds_eval_set(ev, at, value);
    }
    depth--;
  }
  free(stack);
  return ok && eval_get(ev, t, out);
}
