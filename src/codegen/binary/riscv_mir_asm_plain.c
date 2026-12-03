#include "codegen/binary/riscv_ir_internal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RP_LINES 24
#define RP_LINE 96

static const char *const rp_regs[32] = {
    "zero", "ra", "sp", "gp", "tp",  "t0",  "t1", "t2", "s0", "s1", "a0",
    "a1",   "a2", "a3", "a4", "a5",  "a6",  "a7", "s2", "s3", "s4", "s5",
    "s6",   "s7", "s8", "s9", "s10", "s11", "t3", "t4", "t5", "t6"};

typedef struct {
  char line[RP_LINES][RP_LINE];
  int count;
  char head[RP_LINES][RP_LINE];
  int heads;
  char result[16];
  const RvProgram *p;
} RpText;

static int rp_reg(const char *name) {
  int i;
  for (i = 0; i < 32; i++) {
    if (strcmp(rp_regs[i], name) == 0) {
      return i;
    }
  }
  return -1;
}

static int rp_word(char c) {
  return isalnum((unsigned char)c) || c == '_' || c == '.';
}

static int rp_bad_token(const char *s) {
  while (*s) {
    const char *start = s;
    while (*s && rp_word(*s)) {
      s++;
    }
    if (s == start) {
      s++;
      continue;
    }
    if ((start[0] == 'x' && isdigit((unsigned char)start[1])) ||
        (s - start == 2 && strncmp(start, "fp", 2) == 0)) {
      return 1;
    }
  }
  return 0;
}

static void rp_trim(char *s) {
  size_t n = strlen(s);
  size_t a = 0;
  while (n > 0 && isspace((unsigned char)s[n - 1])) {
    s[--n] = '\0';
  }
  while (s[a] && isspace((unsigned char)s[a])) {
    a++;
  }
  memmove(s, s + a, strlen(s + a) + 1);
}

static int rp_split(RpText *t, const char *text) {
  const char *p = text;
  t->count = 0;
  while (*p) {
    const char *end = strchr(p, '\n');
    size_t n;
    if (!end) {
      end = p + strlen(p);
    }
    n = (size_t)(end - p);
    if (n >= RP_LINE) {
      return 0;
    }
    if (t->count >= RP_LINES) {
      return 0;
    }
    memcpy(t->line[t->count], p, n);
    t->line[t->count][n] = '\0';
    rp_trim(t->line[t->count]);
    if (t->line[t->count][0]) {
      t->count++;
    }
    p = *end ? end + 1 : end;
  }
  return 1;
}

static int rp_flow(const char *line) {
  static const char *const stops[] = {"call", "tail", "ret",  "jal", "jalr",
                                      "mret", "sret", "ecall", "ebreak",
                                      "la",   "lla",  "wfi"};
  char op[16];
  size_t i;
  for (i = 0; i + 1 < sizeof(op) && line[i] && !isspace((unsigned char)line[i]);
       i++) {
    op[i] = line[i];
  }
  op[i] = '\0';
  if (op[0] == 'b' || op[0] == 'j' || op[0] == '.' ||
      strncmp(op, "c.", 2) == 0) {
    return 1;
  }
  for (i = 0; i < sizeof(stops) / sizeof(stops[0]); i++) {
    if (strcmp(op, stops[i]) == 0) {
      return 1;
    }
  }
  return strchr(line, ':') != NULL || strchr(line, '#') != NULL ||
         strstr(line, "//") != NULL || rp_bad_token(line);
}

static int rp_binding(const char *line, const char *op, char *reg,
                      char *name) {
  size_t n = strlen(op);
  const char *comma;
  const char *open;
  const char *close;
  if (strncmp(line, op, n) != 0 || !isspace((unsigned char)line[n])) {
    return 0;
  }
  comma = strchr(line, ',');
  open = strchr(line, '{');
  close = strchr(line, '}');
  if (!comma || !open || !close || open < comma || close[1] != '\0' ||
      close - open - 1 <= 0 || close - open - 1 >= 64) {
    return 0;
  }
  if (sscanf(line + n, " %15[a-z0-9]", reg) != 1 || rp_reg(reg) < 0) {
    return 0;
  }
  memcpy(name, open + 1, (size_t)(close - open - 1));
  name[close - open - 1] = '\0';
  return 1;
}

static int rp_word_type(const RvProgram *p, const MtlcType *t) {
  return t && t->size == (size_t)(p->xlen / 8) &&
         t->kind != MTLC_TYPE_FLOAT32 && t->kind != MTLC_TYPE_FLOAT64 &&
         t->kind != MTLC_TYPE_STRUCT && t->kind != MTLC_TYPE_ARRAY &&
         t->kind != MTLC_TYPE_STRING && t->kind != MTLC_TYPE_TAGGED_ENUM;
}

static int rp_param(const RvFnInfo *info, const char *name) {
  size_t i;
  for (i = 0; i < info->fn->parameter_count; i++) {
    if (info->fn->parameter_names[i] &&
        strcmp(info->fn->parameter_names[i], name) == 0) {
      return (int)i;
    }
  }
  return -1;
}

static void rp_rename(RpText *t, int from, const char *old, const char *to) {
  int i;
  for (i = from; i < t->count; i++) {
    char out[RP_LINE * 2];
    const char *s = t->line[i];
    size_t n = 0;
    while (*s) {
      size_t len = strlen(old);
      if (strncmp(s, old, len) == 0 && !rp_word(s[len]) &&
          (s == t->line[i] || !rp_word(s[-1]))) {
        n += (size_t)sprintf(out + n, "%s", to);
        s += len;
      } else {
        out[n++] = *s++;
      }
    }
    out[n] = '\0';
    snprintf(t->line[i], RP_LINE, "%s", out);
  }
}

static int rp_body_fx(const RpText *t, int from, RvAsmFx *fx) {
  char text[RP_LINES * (RP_LINE + 1) + 8];
  size_t n = 0;
  int i;
  text[0] = '\0';
  for (i = from; i < t->count; i++) {
    if (!strchr(t->line[i], '{')) {
      n += (size_t)sprintf(text + n, "%s\n", t->line[i]);
    }
  }
  return rv_asm_effects(t->p, text, fx);
}

static int rp_param_reg(const RvFnInfo *info, int reg) {
  return reg >= RISCV_A0 && reg < RISCV_A0 + (int)info->fn->parameter_count;
}

static int rp_loads(RpText *t, const RvFnInfo *info, const char *ld) {
  int first = 0;
  while (first < t->count) {
    char reg[16];
    char name[64];
    char target[8];
    int k;
    int rd;
    RvAsmFx fx;
    if (!rp_binding(t->line[first], ld, reg, name)) {
      break;
    }
    k = rp_param(info, name);
    if (k < 0 || k >= 8 || !info->symbol ||
        (size_t)k >= info->symbol->param_count ||
        !rp_word_type(t->p, info->symbol->param_types[k])) {
      return -1;
    }
    snprintf(target, sizeof(target), "a%d", k);
    rd = rp_reg(reg);
    first++;
    if (rd == RISCV_A0 + k) {
      continue;
    }
    if (!rp_body_fx(t, first, &fx)) {
      return -1;
    }
    if (!(fx.writes & (1u << rd)) && !(fx.names & (1u << (RISCV_A0 + k))) &&
        !rp_param_reg(info, rd)) {
      rp_rename(t, first, reg, target);
      continue;
    }
    if (rp_param_reg(info, rd) || t->heads >= RP_LINES) {
      return -1;
    }
    snprintf(t->head[t->heads++], RP_LINE, "mv %s, %s", reg, target);
  }
  return first;
}

static int rp_result(RpText *t, const RvFnInfo *info, const char *st,
                     const char *local, int first) {
  char reg[16];
  char name[64];
  int rs;
  RvAsmFx fx;
  t->result[0] = '\0';
  if (!local) {
    return t->count;
  }
  if (t->count <= first ||
      !rp_binding(t->line[t->count - 1], st, reg, name) ||
      strcmp(name, local) != 0 || !info->symbol ||
      !rp_word_type(t->p, info->symbol->return_type)) {
    return -1;
  }
  t->count--;
  rs = rp_reg(reg);
  if (rs == RISCV_A0) {
    return t->count;
  }
  if (!t->heads && !rp_param_reg(info, rs) && rp_body_fx(t, first, &fx) &&
      !(fx.names & (1u << RISCV_A0))) {
    rp_rename(t, first, reg, "a0");
    return t->count;
  }
  snprintf(t->result, sizeof(t->result), "%s", reg);
  return t->count;
}

static int rp_shape(const IRFunction *fn, const IRInstruction **block,
                    const char **local) {
  size_t i;
  *block = NULL;
  *local = NULL;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    switch (in->op) {
    case IR_OP_NOP:
    case IR_OP_DECLARE_LOCAL:
      break;
    case IR_OP_ASSIGN:
      if (in->lhs.kind != IR_OPERAND_INT || *block ||
          in->dest.kind != IR_OPERAND_SYMBOL || !in->dest.name) {
        return 0;
      }
      break;
    case IR_OP_INLINE_ASM:
      if (*block || !in->text) {
        return 0;
      }
      *block = in;
      break;
    case IR_OP_RETURN:
      if (i + 1 != fn->instruction_count) {
        return 0;
      }
      if (in->lhs.kind == IR_OPERAND_SYMBOL && in->lhs.name) {
        *local = in->lhs.name;
      } else if (in->lhs.kind != IR_OPERAND_NONE) {
        return 0;
      }
      break;
    default:
      return 0;
    }
  }
  for (i = 0; *block && i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_ASSIGN &&
        (!*local || strcmp(in->dest.name, *local) != 0)) {
      return 0;
    }
  }
  return *block != NULL;
}

static char *rp_join(const RpText *t, int first) {
  size_t size = (size_t)(t->count + t->heads + 3) * (RP_LINE + 1);
  char *out = malloc(size);
  size_t n = 0;
  int i;
  if (!out) {
    return NULL;
  }
  out[0] = '\0';
  for (i = 0; i < t->heads; i++) {
    n += (size_t)sprintf(out + n, "%s\n", t->head[i]);
  }
  for (i = first; i < t->count; i++) {
    n += (size_t)sprintf(out + n, "%s\n", t->line[i]);
  }
  if (t->result[0]) {
    n += (size_t)sprintf(out + n, "mv a0, %s\n", t->result);
  }
  sprintf(out + n, "ret\n");
  return out;
}

static int rp_own_args(const RpText *t, const RvFnInfo *info,
                       const char *local) {
  RvAsmFx fx;
  unsigned args = local ? 1u << RISCV_A0 : 0;
  size_t k;
  for (k = 0; k < info->fn->parameter_count && k < 8; k++) {
    args |= 1u << (RISCV_A0 + (int)k);
  }
  return rp_body_fx(t, 0, &fx) && !(fx.names & args);
}

static int rp_returns(const RvFnInfo *info) {
  const MtlcType *r = info->symbol ? info->symbol->return_type : NULL;
  return !info->symbol || (r && r->kind != MTLC_TYPE_VOID);
}

static int rp_saved_kept(const RvProgram *p, const char *text) {
  RvAsmFx fx;
  unsigned saved = 0;
  int r;
  for (r = 0; r < 32; r++) {
    if (r == RISCV_GP || r == RISCV_TP || r == 8 || r == 9 ||
        (r >= 18 && r <= 27)) {
      saved |= 1u << r;
    }
  }
  return rv_asm_effects(p, text, &fx) && !(fx.writes & saved);
}

char *rv_plain_asm_text(const RvProgram *p, const RvFnInfo *info) {
  RpText *t;
  const IRInstruction *block;
  const char *local;
  const char *ld = p->xlen == 64 ? "ld" : "lw";
  const char *st = p->xlen == 64 ? "sd" : "sw";
  char *out = NULL;
  int first;
  int i;
  if (!info->fn || info->fn->is_naked || info->fn->is_interrupt ||
      info->fn->is_noinline || !rp_shape(info->fn, &block, &local)) {
    return NULL;
  }
  t = calloc(1, sizeof(*t));
  if (!t) {
    return NULL;
  }
  t->p = p;
  if (!rp_split(t, block->text)) {
    free(t);
    return NULL;
  }
  if (!rp_own_args(t, info, local)) {
    free(t);
    return NULL;
  }
  first = rp_loads(t, info, ld);
  if (first >= 0 && rp_result(t, info, st, local, first) >= 0) {
    for (i = first; i < t->count && !rp_flow(t->line[i]) &&
                    !strchr(t->line[i], '{');
         i++) {
    }
    if (i == t->count && (local || !rp_returns(info))) {
      out = rp_join(t, first);
    }
  }
  free(t);
  if (out && !rp_saved_kept(p, out)) {
    free(out);
    out = NULL;
  }
  return out;
}
