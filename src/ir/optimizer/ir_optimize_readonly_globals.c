#include "ir_optimize_internal.h"
#include "../ir_optimize.h"
#include "codegen/target.h"

typedef struct {
  const char *name;
  long long value;
  int disqualified;
  size_t shadow_gen;
} IRRgCandidate;

typedef struct {
  IRRgCandidate *items;
  size_t count;
  size_t *buckets;
  size_t bucket_count;
} IRRgTable;

static IRRgCandidate *ir_rg_table_find(IRRgTable *table, const char *name) {
  if (!name) {
    return NULL;
  }
  size_t b = mettle_fnv1a_hash(name) & (table->bucket_count - 1);
  while (table->buckets[b]) {
    IRRgCandidate *cand = &table->items[table->buckets[b] - 1];
    if (strcmp(cand->name, name) == 0) {
      return cand;
    }
    b = (b + 1) & (table->bucket_count - 1);
  }
  return NULL;
}

static void ir_rg_mark_shadows(IRRgTable *table, const IRFunction *fn,
                               size_t gen) {
  for (size_t p = 0; p < fn->parameter_count; p++) {
    if (fn->parameter_names && fn->parameter_names[p]) {
      IRRgCandidate *cand = ir_rg_table_find(table, fn->parameter_names[p]);
      if (cand) {
        cand->shadow_gen = gen;
      }
    }
  }
  for (size_t i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *ins = &fn->instructions[i];
    if (ins->op == IR_OP_DECLARE_LOCAL &&
        ir_operand_is_symbol(&ins->dest) && ins->text) {
      IRRgCandidate *cand = ir_rg_table_find(table, ins->dest.name);
      if (cand) {
        cand->shadow_gen = gen;
      }
    }
  }
}

static void ir_rg_fold_operand(IRRgTable *table, IROperand *operand,
                               size_t gen, int *changed) {
  if (operand->kind != IR_OPERAND_SYMBOL || !operand->name) {
    return;
  }
  IRRgCandidate *cand = ir_rg_table_find(table, operand->name);
  if (!cand || cand->disqualified || cand->shadow_gen == gen) {
    return;
  }
  long long value = cand->value;
  ir_operand_destroy(operand);
  *operand = ir_operand_int(value);
  if (changed) {
    *changed = 1;
  }
}

static void ir_rg_disqualify(IRRgTable *table, const char *name) {
  IRRgCandidate *cand = ir_rg_table_find(table, name);
  if (cand) {
    cand->disqualified = 1;
  }
}

static void ir_rg_disqualify_initializer_targets(IRRgTable *table,
                                                 const IRProgram *program) {
  for (size_t s = 0; s < program->module_symbol_count; s++) {
    const IRModuleSymbol *symbol = &program->module_symbols[s];
    ir_rg_disqualify(table, symbol->init_symbol_ref);
    if (symbol->is_extern) {
      ir_rg_disqualify(table, symbol->link_name);
    }
    for (size_t r = 0; r < symbol->init_reloc_count; r++) {
      ir_rg_disqualify(table, symbol->init_relocs[r].symbol);
    }
  }
}

int ir_fold_readonly_globals_pass(IRProgram *program,
                                  const IRGlobalIntConst *consts,
                                  size_t count, int *changed) {
  if (!program || !consts || count == 0) {
    return 1;
  }

  IRRgTable table = {0};
  table.items = calloc(count, sizeof(IRRgCandidate));
  size_t nb = 64;
  while (nb < count * 2) {
    nb *= 2;
  }
  table.buckets = calloc(nb, sizeof(size_t));
  if (!table.items || !table.buckets) {
    free(table.items);
    free(table.buckets);
    return 0;
  }
  table.bucket_count = nb;
  for (size_t c = 0; c < count; c++) {
    if (!consts[c].name || ir_rg_table_find(&table, consts[c].name)) {
      continue;
    }
    IRRgCandidate *cand = &table.items[table.count];
    cand->name = consts[c].name;
    cand->value = consts[c].value;
    cand->shadow_gen = 0;
    size_t b = mettle_fnv1a_hash(cand->name) & (nb - 1);
    while (table.buckets[b]) {
      b = (b + 1) & (nb - 1);
    }
    table.buckets[b] = ++table.count;
  }

  if (mtlc_target_is_riscv()) {
    ir_rg_disqualify_initializer_targets(&table, program);
  }

  size_t gen = 0;
  for (size_t f = 0; f < program->function_count; f++) {
    const IRFunction *fn = program->functions[f];
    if (!fn) {
      continue;
    }
    gen++;
    ir_rg_mark_shadows(&table, fn, gen);
    for (size_t i = 0; i < fn->instruction_count; i++) {
      const IRInstruction *ins = &fn->instructions[i];
      if (ins->op == IR_OP_ADDRESS_OF && ins->lhs.kind == IR_OPERAND_SYMBOL &&
          ins->lhs.name) {
        IRRgCandidate *cand = ir_rg_table_find(&table, ins->lhs.name);
        if (cand && cand->shadow_gen != gen) {
          cand->disqualified = 1;
        }
      }
      if (ir_instruction_writes_destination(ins) &&
          ir_operand_is_symbol(&ins->dest)) {
        IRRgCandidate *cand = ir_rg_table_find(&table, ins->dest.name);
        if (cand && cand->shadow_gen != gen) {
          cand->disqualified = 1;
        }
      }
      if (ins->op == IR_OP_INLINE_ASM && ins->text) {
        for (size_t c = 0; c < table.count; c++) {
          if (table.items[c].shadow_gen != gen &&
              (mtlc_target_is_riscv()
                   ? ir_inline_asm_names_symbol(ins->text, table.items[c].name)
                   : ir_inline_asm_binds_symbol(ins->text,
                                                table.items[c].name))) {
            table.items[c].disqualified = 1;
          }
        }
      }
    }
  }

  for (size_t f = 0; f < program->function_count; f++) {
    IRFunction *fn = program->functions[f];
    if (!fn) {
      continue;
    }
    gen++;
    ir_rg_mark_shadows(&table, fn, gen);
    for (size_t i = 0; i < fn->instruction_count; i++) {
      IRInstruction *ins = &fn->instructions[i];
      if (ins->op == IR_OP_ADDRESS_OF) {
        continue;
      }
      ir_rg_fold_operand(&table, &ins->lhs, gen, changed);
      ir_rg_fold_operand(&table, &ins->rhs, gen, changed);
      for (size_t a = 0; a < ins->argument_count; a++) {
        ir_rg_fold_operand(&table, &ins->arguments[a], gen, changed);
      }
    }
  }

  free(table.items);
  free(table.buckets);
  return 1;
}
