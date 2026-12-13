#include "ir_block_cycles.h"
#include "../common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CYCLES_TAG "mettle-cycles"
#define CYCLES_FORMAT 1
#define CYCLES_MAIN "main"

typedef struct {
  unsigned long long key;
  long long most;
  long long runs;
  int used;
} CyclesEntry;

struct IRBlockCycles {
  CyclesEntry *entries;
  size_t count;
  size_t capacity;
};

IRFunction *ir_program_find_function(IRProgram *program, const char *name);
int ir_deadline_is_helper(const char *name);

static int cycles_order(const void *left, const void *right) {
  unsigned long long a = ((const CyclesEntry *)left)->key;
  unsigned long long b = ((const CyclesEntry *)right)->key;
  return a < b ? -1 : a > b;
}

static int cycles_note(IRBlockCycles *cycles, unsigned long long key,
                       long long most, long long runs) {
  if (cycles->count == cycles->capacity) {
    size_t next = cycles->capacity ? cycles->capacity * 2 : 64;
    CyclesEntry *grown = realloc(cycles->entries, next * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    cycles->entries = grown;
    cycles->capacity = next;
  }
  CyclesEntry *entry = &cycles->entries[cycles->count++];
  entry->key = key;
  entry->most = most;
  entry->runs = runs;
  entry->used = 0;
  return 1;
}

static void cycles_settle(IRBlockCycles *cycles) {
  size_t kept = 0;
  if (!cycles->count) {
    return;
  }
  qsort(cycles->entries, cycles->count, sizeof(*cycles->entries),
        cycles_order);
  for (size_t i = 1; i < cycles->count; i++) {
    CyclesEntry *last = &cycles->entries[kept];
    const CyclesEntry *entry = &cycles->entries[i];
    if (entry->key != last->key) {
      cycles->entries[++kept] = *entry;
      continue;
    }
    last->most = entry->most > last->most ? entry->most : last->most;
    last->runs = entry->runs > last->runs ? entry->runs : last->runs;
  }
  cycles->count = kept + 1;
}

static int cycles_read_header(const char *text, const char *build,
                              const char *path, char *error,
                              size_t error_size) {
  int format = 0;
  int at = 0;
  char measured[128];
  size_t length;
  if (sscanf(text, " build %d %n", &format, &at) != 1 || !at) {
    return 0;
  }
  length = strcspn(text + at, "\r\n");
  if (length >= sizeof(measured)) {
    length = sizeof(measured) - 1;
  }
  memcpy(measured, text + at, length);
  measured[length] = '\0';
  if (format != CYCLES_FORMAT) {
    snprintf(error, error_size,
             "'%s' is block-cycle format %d and this compiler reads %d; "
             "measure again with this compiler",
             path, format, CYCLES_FORMAT);
  } else if (strcmp(measured, build) != 0) {
    snprintf(error, error_size,
             "'%s' was measured on a '%s' build and this is a '%s' build; "
             "cycles of one are not the cycles of the other",
             path, measured, build);
  }
  return 1;
}

IRBlockCycles *ir_block_cycles_load(const char *path, const char *build,
                                    char *error, size_t error_size) {
  char line[1024];
  int headers = 0;
  FILE *file = fopen(path, "rb");
  IRBlockCycles *cycles = calloc(1, sizeof(*cycles));
  error[0] = '\0';
  if (!file || !cycles) {
    snprintf(error, error_size, "could not read '%s'", path);
  }
  while (!error[0] && fgets(line, sizeof(line), file)) {
    unsigned long long key = 0;
    long long most = 0;
    long long runs = 0;
    const char *tag = strstr(line, CYCLES_TAG);
    if (!tag) {
      continue;
    }
    tag += strlen(CYCLES_TAG);
    if (strncmp(tag, " stopped", 8) == 0) {
      snprintf(error, error_size,
               "'%s' says the board's cycle counter never moved, so it holds "
               "no measurement",
               path);
    } else if (sscanf(tag, " block %llu %lld %lld", &key, &most, &runs) == 3) {
      if (runs > 0 && most >= 0 && !cycles_note(cycles, key, most, runs)) {
        snprintf(error, error_size, "out of memory reading '%s'", path);
      }
    } else {
      headers += cycles_read_header(tag, build, path, error, error_size);
    }
  }
  if (file) {
    fclose(file);
  }
  if (!error[0] && (!headers || !cycles->count)) {
    snprintf(error, error_size,
             "'%s' holds no block cycles; build with --measure-cycles, run "
             "that program on the board and save what it prints",
             path);
  }
  if (error[0]) {
    ir_block_cycles_free(cycles);
    return NULL;
  }
  cycles_settle(cycles);
  return cycles;
}

void ir_block_cycles_free(IRBlockCycles *cycles) {
  if (cycles) {
    free(cycles->entries);
    free(cycles);
  }
}

int ir_block_cycles_find(IRBlockCycles *cycles, unsigned long long key,
                         long long *most, long long *runs) {
  CyclesEntry wanted = {key, 0, 0, 0};
  CyclesEntry *entry =
      cycles ? bsearch(&wanted, cycles->entries, cycles->count,
                       sizeof(*cycles->entries), cycles_order)
             : NULL;
  if (!entry) {
    return 0;
  }
  entry->used = 1;
  *most = entry->most;
  *runs = entry->runs;
  return 1;
}

size_t ir_block_cycles_used(const IRBlockCycles *cycles) {
  size_t used = 0;
  for (size_t i = 0; cycles && i < cycles->count; i++) {
    used += cycles->entries[i].used != 0;
  }
  return used;
}

static unsigned long long key_mix(unsigned long long hash, const void *bytes,
                                  size_t count) {
  const unsigned char *at = (const unsigned char *)bytes;
  for (size_t i = 0; i < count; i++) {
    hash = (hash ^ at[i]) * 1099511628211ull;
  }
  return hash;
}

static unsigned long long key_mix_text(unsigned long long hash,
                                       const char *text) {
  return key_mix(hash, text ? text : "", text ? strlen(text) + 1 : 1);
}

static unsigned long long key_mix_operand(unsigned long long hash,
                                          const IROperand *operand) {
  int kind = (int)operand->kind;
  hash = key_mix(hash, &kind, sizeof(kind));
  if (operand->kind == IR_OPERAND_INT) {
    hash = key_mix(hash, &operand->int_value, sizeof(operand->int_value));
  }
  return hash;
}

unsigned long long ir_block_cycles_key(const IRFunction *function,
                                       const IRBasicBlock *block,
                                       size_t index) {
  unsigned long long hash = 14695981039346656037ull;
  hash = key_mix_text(hash, function->name);
  hash = key_mix(hash, &index, sizeof(index));
  for (size_t i = 0; i < block->instruction_count; i++) {
    const IRInstruction *insn = &block->instructions[i];
    int op = (int)insn->op;
    hash = key_mix(hash, &op, sizeof(op));
    hash = key_mix_operand(hash, &insn->lhs);
    hash = key_mix_operand(hash, &insn->rhs);
    if (insn->op == IR_OP_BINARY || insn->op == IR_OP_UNARY ||
        insn->op == IR_OP_CALL || insn->op == IR_OP_CAST ||
        insn->op == IR_OP_INLINE_ASM) {
      hash = key_mix_text(hash, insn->text);
    }
  }
  return hash & 0x7fffffffffffffffull;
}

static int cycles_insert(IRFunction *function, size_t at, const char *callee,
                         const IROperand *arguments, size_t count,
                         SourceLocation location) {
  IRInstruction call = {0};
  IROperand held[2];
  for (size_t i = 0; i < count && i < 2; i++) {
    held[i] = arguments[i];
  }
  call.op = IR_OP_CALL;
  call.location = location;
  call.text = (char *)callee;
  call.arguments = count ? held : NULL;
  call.argument_count = count;
  return ir_function_insert_instruction(function, at, &call);
}

typedef struct {
  IRFunction **items;
  size_t count;
  size_t capacity;
} CyclesReach;

static int reach_add(CyclesReach *reach, IRFunction *function) {
  if (!function || !function->instruction_count || function->is_naked ||
      ir_deadline_is_helper(function->name) ||
      strncmp(function->name, "mettle_cycles_", 14) == 0) {
    return 1;
  }
  for (size_t i = 0; i < reach->count; i++) {
    if (reach->items[i] == function) {
      return 1;
    }
  }
  if (reach->count == reach->capacity) {
    size_t next = reach->capacity ? reach->capacity * 2 : 32;
    IRFunction **grown = realloc(reach->items, next * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    reach->items = grown;
    reach->capacity = next;
  }
  reach->items[reach->count++] = function;
  return 1;
}

static int cycles_probe_function(IRFunction *function, size_t *next) {
  size_t count = 0;
  const IRBasicBlock *blocks;
  unsigned long long *keys;
  size_t *sites;
  int ok = 1;
  ir_function_clear_cfg(function);
  blocks = ir_function_blocks(function, &count);
  keys = calloc(count ? count : 1, sizeof(*keys));
  sites = calloc(count ? count : 1, sizeof(*sites));
  if (!blocks || !keys || !sites) {
    free(keys);
    free(sites);
    return 0;
  }
  for (size_t b = 0; b < count; b++) {
    keys[b] = ir_block_cycles_key(function, &blocks[b], b);
    sites[b] = blocks[b].first_instruction;
  }
  size_t limit = function->instruction_count;
  for (size_t b = count; ok && b-- > 0;) {
    size_t site = sites[b];
    for (size_t i = limit; ok && i-- > site;) {
      if (function->instructions[i].op == IR_OP_RETURN) {
        ok = cycles_insert(function, i, "mettle_cycles_leave", NULL, 0,
                           function->instructions[i].location);
      }
    }
    limit = site;
    if (site < function->instruction_count &&
        function->instructions[site].op == IR_OP_LABEL) {
      site++;
    }
    IROperand arguments[2] = {ir_operand_int((long long)(*next + b)),
                              ir_operand_int((long long)keys[b])};
    SourceLocation where =
        function->instructions[site < function->instruction_count
                                   ? site
                                   : function->instruction_count - 1]
            .location;
    ok = ok && cycles_insert(function, site, "mettle_cycles_block", arguments,
                             2, where);
  }
  ok = ok && cycles_insert(function, 0, "mettle_cycles_enter", NULL, 0,
                           function->location);
  *next += count;
  free(keys);
  free(sites);
  return ok;
}

static int cycles_wrap_main(IRProgram *program, const char *build,
                            size_t blocks) {
  IRFunction *entry = ir_program_find_function(program, CYCLES_MAIN);
  IROperand arguments[2];
  int ok = 1;
  if (!entry || !entry->instruction_count) {
    return 0;
  }
  for (size_t i = entry->instruction_count; ok && i-- > 0;) {
    if (entry->instructions[i].op == IR_OP_RETURN) {
      ok = cycles_insert(entry, i, "mettle_cycles_report", NULL, 0,
                         entry->instructions[i].location);
    }
  }
  arguments[0] = ir_operand_int((long long)blocks);
  arguments[1] = ir_operand_string(build);
  ok = ok && cycles_insert(entry, 0, "mettle_cycles_start", arguments, 2,
                           entry->location);
  ir_operand_destroy(&arguments[1]);
  return ok;
}

int ir_block_cycles_instrument(IRProgram *program, const char *build,
                               size_t *blocks_out, char *error,
                               size_t error_size) {
  CyclesReach reach = {0};
  size_t blocks = 0;
  int ok = 1;
  for (size_t i = 0; ok && i < program->function_count; i++) {
    if (program->functions[i] && program->functions[i]->has_deadline) {
      ok = reach_add(&reach, program->functions[i]);
    }
  }
  if (ok && reach.count == 0) {
    snprintf(error, error_size,
             "no function declares a 'where cycles < N' deadline, so there is "
             "no block to measure");
    return 0;
  }
  for (size_t r = 0; ok && r < reach.count; r++) {
    const IRFunction *function = reach.items[r];
    for (size_t i = 0; ok && i < function->instruction_count; i++) {
      const IRInstruction *insn = &function->instructions[i];
      if (insn->op == IR_OP_CALL && insn->text) {
        ok = reach_add(&reach, ir_program_find_function(program, insn->text));
      }
    }
  }
  for (size_t r = 0; ok && r < reach.count; r++) {
    ok = cycles_probe_function(reach.items[r], &blocks);
  }
  if (ok && !cycles_wrap_main(program, build, blocks)) {
    snprintf(error, error_size,
             "the program has no 'main' to start and print the measurement");
    ok = 0;
  } else if (!ok) {
    snprintf(error, error_size, "out of memory placing the cycle probes");
  }
  free(reach.items);
  *blocks_out = blocks;
  return ok;
}
