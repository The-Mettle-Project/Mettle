#include "codegen/binary/riscv_stack.h"
#include "codegen/binary/riscv_vector.h"

#include <stdlib.h>
#include <string.h>

static size_t rs_first_item_at(const RiscvEmit *e, size_t offset) {
  size_t lo = 0;
  size_t hi = e->item_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (e->items[mid].offset < offset) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo;
}

size_t rs_fn_of_item(const RsCtx *c, size_t item) {
  size_t lo = 0;
  size_t hi = c->fn_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (c->fns[mid].end <= item) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo < c->fn_count && c->fns[lo].start <= item ? lo : RS_NO_FN;
}

size_t rs_fn_by_name(const RsCtx *c, const char *name) {
  size_t lo = 0;
  size_t hi = c->name_count;
  while (name && lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    int cmp = strcmp(c->names[mid], name);
    if (cmp == 0) {
      size_t fn = c->by_name[mid];
      while (fn + 1 < c->fn_count && c->fns[fn].end == c->fns[fn].start &&
             c->fns[fn + 1].start == c->fns[fn].start) {
        fn++;
      }
      return fn;
    }
    if (cmp < 0) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return RS_NO_FN;
}

size_t rs_label_item(const RsCtx *c, int label) {
  if (label < 0 || label >= c->e->label_count) {
    return (size_t)-1;
  }
  return c->e->label_item[label];
}

static RsStep rs_make(RsFlow flow, size_t target) {
  RsStep s;
  s.flow = flow;
  s.target = target;
  return s;
}

static RsStep rs_jump_step(const RsCtx *c, size_t fn, const RiscvItem *it) {
  size_t target = rs_label_item(c, it->label);
  const RsFn *f = &c->fns[fn];
  if (target == (size_t)-1) {
    return rs_make(RS_STOP, 0);
  }
  if (it->inst.rd != RISCV_ZERO) {
    return rs_make(RS_CALL, target);
  }
  if (target > f->start && target < f->end &&
      c->e->items[target].offset != f->off) {
    return rs_make(RS_GOTO, target);
  }
  return rs_make(RS_TAIL, target);
}

static RsStep rs_symbol_step(const RsCtx *c, const RiscvItem *it) {
  size_t fn = rs_fn_by_name(c, it->symbol);
  size_t target = fn == RS_NO_FN ? (size_t)-1 : c->fns[fn].start;
  if (target == (size_t)-1) {
    return rs_make(it->inst.rd == RISCV_ZERO ? RS_IJUMP : RS_ICALL, 0);
  }
  return rs_make(it->inst.rd == RISCV_ZERO ? RS_TAIL : RS_CALL, target);
}

static RsStep rs_inst_step(const RiscvItem *it) {
  const RiscvInst *in = &it->inst;
  switch (in->op) {
  case RISCV_OP_MRET:
  case RISCV_OP_SRET:
  case RISCV_OP_CM_POPRET:
  case RISCV_OP_CM_POPRETZ:
    return rs_make(RS_RET, 0);
  case RISCV_OP_JALR:
    if (in->rd != RISCV_ZERO) {
      return rs_make(RS_ICALL, 0);
    }
    return rs_make(in->rs1 == RISCV_RA ? RS_RET : RS_IJUMP, 0);
  case RISCV_OP_JAL:
    return rs_make(RS_STOP, 0);
  default:
    return rs_make(RS_FALL, 0);
  }
}

static int rs_keep_return(const RsCtx *c, size_t fn, const RiscvItem *it) {
  const char *name = c->fns[fn].name;
  return it->inst.op == RISCV_OP_JALR && it->inst.rd == RISCV_ZERO &&
         it->inst.rs1 == RISCV_T6 && name &&
         (strcmp(name, RV_KEEP_FILL_NAME) == 0 ||
          strcmp(name, RV_KEEP_COPY_NAME) == 0);
}

static int rs_vector_word(const RiscvItem *it) {
  char text[96];
  uint32_t word;
  if (it->byte_count != 4 || !it->bytes) {
    return 0;
  }
  word = (uint32_t)it->bytes[0] | (uint32_t)it->bytes[1] << 8 |
         (uint32_t)it->bytes[2] << 16 | (uint32_t)it->bytes[3] << 24;
  return riscv_vector_format(NULL, word, text, sizeof(text)) >= 0;
}

RsStep rs_step(const RsCtx *c, size_t fn, size_t item) {
  const RiscvItem *it = &c->e->items[item];
  switch (it->kind) {
  case RISCV_ITEM_INST:
    return rs_keep_return(c, fn, it) ? rs_make(RS_RET, 0) : rs_inst_step(it);
  case RISCV_ITEM_BRANCH:
    return rs_make(RS_BRANCH, rs_label_item(c, it->label));
  case RISCV_ITEM_JUMP:
  case RISCV_ITEM_CALL:
    return rs_jump_step(c, fn, it);
  case RISCV_ITEM_SYMBOL_CALL:
    return rs_symbol_step(c, it);
  case RISCV_ITEM_DATA:
    return rs_make(rs_vector_word(it) ? RS_FALL : RS_STOP, 0);
  case RISCV_ITEM_LABEL_DISTANCE:
    return rs_make(RS_STOP, 0);
  default:
    return rs_make(RS_FALL, 0);
  }
}

static int rs_mark_item(const RiscvItem *it) {
  return it->kind == RISCV_ITEM_LABEL || it->kind == RISCV_ITEM_ALIGN;
}

static int rs_plain_ijump(const RiscvItem *it) {
  return it->kind == RISCV_ITEM_INST && it->inst.op == RISCV_OP_JALR &&
         it->inst.rd == RISCV_ZERO;
}

static int rs_tables_follow_jumps(const RsCtx *c, size_t fn) {
  size_t last = (size_t)-1;
  size_t i;
  for (i = c->fns[fn].start; i < c->fns[fn].end; i++) {
    const RiscvItem *it = &c->e->items[i];
    if (rs_mark_item(it)) {
      continue;
    }
    if (it->kind == RISCV_ITEM_LABEL_DISTANCE &&
        (last == (size_t)-1 ||
         (c->e->items[last].kind != RISCV_ITEM_LABEL_DISTANCE &&
          !rs_plain_ijump(&c->e->items[last])))) {
      return 0;
    }
    last = i;
  }
  return 1;
}

int rs_jump_table(const RsCtx *c, size_t fn, size_t item, size_t *first,
                  size_t *count) {
  size_t end = c->fns[fn].end;
  size_t at = item + 1;
  size_t n = 0;
  while (at < end && rs_mark_item(&c->e->items[at])) {
    at++;
  }
  while (at + n < end &&
         c->e->items[at + n].kind == RISCV_ITEM_LABEL_DISTANCE) {
    n++;
  }
  if (n) {
    *first = at;
    *count = n;
    return 1;
  }
  return rs_tables_follow_jumps(c, fn) ? 0 : -1;
}

const char *rs_name(const char *name) {
  const char *p = name;
  if (strncmp(p, "__import_", 9) != 0) {
    return name;
  }
  p += 9;
  while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f')) {
    p++;
  }
  return *p == '_' && p[1] ? p + 1 : name;
}

void rs_where(const RsCtx *c, size_t item, char *out, size_t size) {
  size_t fn = rs_fn_of_item(c, item);
  if (fn == RS_NO_FN) {
    snprintf(out, size, "0x%zx", c->e->items[item].offset);
    return;
  }
  if (c->e->items[item].offset == c->fns[fn].off) {
    snprintf(out, size, "%s", rs_name(c->fns[fn].name));
    return;
  }
  snprintf(out, size, "%s+0x%zx", rs_name(c->fns[fn].name),
           c->e->items[item].offset - c->fns[fn].off);
}

static int rs_compare_fn(const void *a, const void *b) {
  const RsFn *x = (const RsFn *)a;
  const RsFn *y = (const RsFn *)b;
  if (x->off != y->off) {
    return x->off < y->off ? -1 : 1;
  }
  return strcmp(x->name, y->name);
}

static int rs_collect_fns(RsCtx *c, size_t base) {
  const BinaryEmitter *em = c->p->emitter;
  size_t i;
  c->fns = calloc(em->symbol_count + 1, sizeof(*c->fns));
  if (!c->fns) {
    return 0;
  }
  for (i = 0; i < em->symbol_count; i++) {
    const BinarySymbol *s = &em->symbols[i];
    if (s->section_index != c->text || s->value < base ||
        s->value - base > c->e->code_size) {
      continue;
    }
    c->fns[c->fn_count].name = s->name;
    c->fns[c->fn_count].off = s->value - base;
    c->fn_count++;
  }
  qsort(c->fns, c->fn_count, sizeof(*c->fns), rs_compare_fn);
  return 1;
}

static void rs_extents(RsCtx *c) {
  size_t i;
  for (i = 0; i < c->fn_count; i++) {
    c->fns[i].start = rs_first_item_at(c->e, c->fns[i].off);
  }
  for (i = 0; i < c->fn_count; i++) {
    c->fns[i].end =
        i + 1 < c->fn_count ? c->fns[i + 1].start : c->e->item_count;
    c->fns[i].res.deep = RS_NO_FN;
  }
}

typedef struct {
  const char *name;
  size_t fn;
} RsName;

static int rs_compare_name(const void *a, const void *b) {
  return strcmp(((const RsName *)a)->name, ((const RsName *)b)->name);
}

static int rs_sort_names(RsCtx *c) {
  RsName *all = calloc(c->name_count + 1, sizeof(*all));
  size_t i;
  if (!all) {
    return 0;
  }
  for (i = 0; i < c->name_count; i++) {
    all[i].name = c->fns[c->by_name[i]].name;
    all[i].fn = c->by_name[i];
  }
  qsort(all, c->name_count, sizeof(*all), rs_compare_name);
  for (i = 0; i < c->name_count; i++) {
    c->names[i] = all[i].name;
    c->by_name[i] = all[i].fn;
  }
  free(all);
  return 1;
}

static void rs_merge_aliases(RsCtx *c) {
  size_t i;
  for (i = 0; i < c->fn_count; i++) {
    c->by_name[c->name_count++] = i;
  }
  for (i = 0; i + 1 < c->fn_count; i++) {
    if (c->fns[i].start == c->fns[i + 1].start) {
      c->fns[i].end = c->fns[i].start;
    }
  }
}

static void rs_attach_ir(RsCtx *c) {
  size_t i;
  for (i = 0; i < c->p->fn_count; i++) {
    const RvFnInfo *info = &c->p->fns[i];
    size_t fn;
    if (info->label < 0) {
      continue;
    }
    fn = rs_fn_by_name(c, info->symbol ? rv_link_name(info->symbol)
                                       : info->fn->name);
    if (fn == RS_NO_FN) {
      continue;
    }
    c->fns[fn].ir = info->fn;
    c->fns[fn].sym = info->symbol;
    c->fns[fn].interrupt = info->fn && info->fn->is_interrupt;
  }
}

static void rs_mark_taken(RsCtx *c, size_t fn) {
  if (fn != RS_NO_FN) {
    c->fns[fn].addr_taken = 1;
  }
}

static size_t rs_fn_at_label(const RsCtx *c, int label) {
  size_t item = rs_label_item(c, label);
  size_t fn = item == (size_t)-1 ? RS_NO_FN : rs_fn_of_item(c, item);
  if (fn == RS_NO_FN || c->e->items[item].offset != c->fns[fn].off) {
    return RS_NO_FN;
  }
  return fn;
}

static int rs_feeds_mtvec(const RsCtx *c, size_t item, int reg) {
  size_t k;
  for (k = item + 1; k < c->e->item_count && k <= item + 4; k++) {
    const RiscvItem *it = &c->e->items[k];
    if (it->kind == RISCV_ITEM_INST && it->inst.op == RISCV_OP_CSRRW &&
        it->inst.csr == 0x305 && it->inst.rs1 == reg) {
      return 1;
    }
  }
  return 0;
}

static void rs_trap_entries(RsCtx *c) {
  size_t i;
  for (i = 0; i < c->e->item_count; i++) {
    const RiscvItem *it = &c->e->items[i];
    size_t fn = RS_NO_FN;
    if (it->kind == RISCV_ITEM_LABEL_ADDRESS) {
      fn = rs_fn_at_label(c, it->label);
    } else if (it->kind == RISCV_ITEM_SYMBOL_PAIR &&
               it->inst.op == RISCV_OP_ADDI) {
      fn = rs_fn_by_name(c, it->symbol);
    }
    if (fn != RS_NO_FN && rs_feeds_mtvec(c, i, it->inst.rd)) {
      c->fns[fn].interrupt = 1;
    }
  }
}

static void rs_address_taken(RsCtx *c) {
  const BinaryEmitter *em = c->p->emitter;
  size_t i;
  for (i = 0; i < c->e->item_count; i++) {
    const RiscvItem *it = &c->e->items[i];
    if (it->kind == RISCV_ITEM_LABEL_ADDRESS) {
      rs_mark_taken(c, rs_fn_at_label(c, it->label));
    } else if (it->kind == RISCV_ITEM_SYMBOL_PAIR &&
               it->inst.op == RISCV_OP_ADDI) {
      rs_mark_taken(c, rs_fn_by_name(c, it->symbol));
    }
  }
  for (i = 0; i < em->relocation_count; i++) {
    if (em->relocations[i].section_index != c->text) {
      rs_mark_taken(c, rs_fn_by_name(c, em->relocations[i].symbol_name));
    }
  }
}

int rs_build(RsCtx *c, size_t base) {
  if (!rs_collect_fns(c, base)) {
    return 0;
  }
  rs_extents(c);
  c->by_name = calloc(c->fn_count + 1, sizeof(*c->by_name));
  c->names = calloc(c->fn_count + 1, sizeof(*c->names));
  c->path = calloc(c->fn_count + 1, sizeof(*c->path));
  c->path_flat = calloc(c->fn_count + 1, 1);
  c->seen = calloc(c->p->fn_count + 1, sizeof(*c->seen));
  if (!c->by_name || !c->names || !c->path || !c->path_flat || !c->seen) {
    return 0;
  }
  rs_merge_aliases(c);
  if (!rs_sort_names(c)) {
    return 0;
  }
  rs_attach_ir(c);
  rs_address_taken(c);
  rs_trap_entries(c);
  return 1;
}
