#include "riscv_pgo.h"
#include "../../common.h"
#include "../../ir/ir_pgo.h"
#include "riscv_mir_objective.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  char *name;
  long long steps;
} RpHeat;

static RpHeat *g_rp_heat = NULL;
static size_t g_rp_heat_count = 0;
static long long g_rp_heat_total = 0;

static int rp_heat_keep(const IRProgram *program);

static int rp_counted(const IRFunction *fn) {
  return fn && fn->name && fn->instruction_count > 0 &&
         strncmp(fn->name, "mettle_profile_", 15) != 0 &&
         strncmp(fn->name, "__inl_", 6) != 0;
}

static int rp_runtime(const IRFunction *fn) {
  const char *file = fn->location.filename;
  return fn->is_naked ||
         (mettle_path_find(file, "std/rt/") || mettle_path_find(file, "std/board/"));
}

static int rp_insert_call(IRFunction *fn, size_t at, const char *callee,
                          int has_argument, long long argument,
                          SourceLocation location) {
  IRInstruction call;
  IROperand operand;
  int ok;
  memset(&call, 0, sizeof(call));
  call.op = IR_OP_CALL;
  call.location = location;
  call.text = mettle_strdup(callee);
  if (!call.text) {
    return 0;
  }
  if (has_argument) {
    operand = ir_operand_int(argument);
    call.argument_count = 1;
    call.arguments = &operand;
  }
  ok = ir_function_insert_instruction(fn, at, &call);
  mettle_free_string(call.text);
  return ok;
}

static int rp_instrument_function(IRFunction *fn, long long *next) {
  size_t i;
  long long first = *next;
  long long id;
  size_t labels = 0;
  for (i = 0; i < fn->instruction_count; i++) {
    labels += fn->instructions[i].op == IR_OP_LABEL;
  }
  *next += 1 + (long long)labels;
  if (rp_runtime(fn)) {
    return 1;
  }
  id = first + (long long)labels;
  for (i = fn->instruction_count; i-- > 0;) {
    if (fn->instructions[i].op != IR_OP_LABEL) {
      continue;
    }
    if (!rp_insert_call(fn, i + 1, "mettle_profile_block", 1, id,
                        fn->instructions[i].location)) {
      return 0;
    }
    id--;
  }
  return rp_insert_call(fn, 0, "mettle_profile_block", 1, first,
                        fn->instructions[0].location);
}

static int rp_is_exit(const char *name) {
  static const char *const exits[] = {"exit", "_exit", "mettle_linux_exit",
                                      "mettle_bare_exit", "mettle_board_exit"};
  size_t k;
  for (k = 0; name && k < sizeof(exits) / sizeof(exits[0]); k++) {
    if (strcmp(name, exits[k]) == 0) {
      return 1;
    }
  }
  return 0;
}

static int rp_reroute_exits(IRFunction *fn) {
  size_t i;
  if (!fn->name || strncmp(fn->name, "mettle_profile_", 15) == 0) {
    return 1;
  }
  for (i = 0; i < fn->instruction_count; i++) {
    IRInstruction *in = &fn->instructions[i];
    char *text;
    if (in->op != IR_OP_CALL || !rp_is_exit(in->text)) {
      continue;
    }
    text = mettle_strdup("mettle_profile_exit");
    if (!text) {
      return 0;
    }
    mettle_free_string(in->text);
    in->text = text;
  }
  return 1;
}

static int rp_hook_main(IRFunction *fn, long long total) {
  size_t i;
  for (i = fn->instruction_count; i-- > 0;) {
    if (fn->instructions[i].op == IR_OP_RETURN &&
        !rp_insert_call(fn, i, "mettle_profile_flush", 0, 0,
                        fn->instructions[i].location)) {
      return 0;
    }
  }
  return rp_insert_call(fn, 0, "mettle_profile_start", 1, total,
                        fn->instructions[0].location);
}

int riscv_pgo_instrument(IRProgram *program, char *error, size_t error_size) {
  long long next = 0;
  IRFunction *main_fn = NULL;
  size_t f;
  for (f = 0; f < program->function_count; f++) {
    IRFunction *fn = program->functions[f];
    if (!rp_counted(fn)) {
      continue;
    }
    if (strcmp(fn->name, "main") == 0) {
      main_fn = fn;
    }
    if (!rp_instrument_function(fn, &next)) {
      snprintf(error, error_size, "out of memory");
      return 0;
    }
  }
  if (!main_fn) {
    snprintf(error, error_size,
             "--pgo-gen needs a main function to start and write the counts");
    return 0;
  }
  for (f = 0; f < program->function_count; f++) {
    IRFunction *fn = program->functions[f];
    if (fn && !rp_reroute_exits(fn)) {
      snprintf(error, error_size, "out of memory");
      return 0;
    }
  }
  if (!rp_hook_main(main_fn, next)) {
    snprintf(error, error_size, "out of memory");
    return 0;
  }
  return 1;
}

static long long rp_expected_blocks(const IRProgram *program) {
  long long total = 0;
  size_t f;
  size_t i;
  for (f = 0; f < program->function_count; f++) {
    const IRFunction *fn = program->functions[f];
    if (!rp_counted(fn)) {
      continue;
    }
    total++;
    for (i = 0; i < fn->instruction_count; i++) {
      total += fn->instructions[i].op == IR_OP_LABEL;
    }
  }
  return total;
}

static long long rp_file_blocks(const char *path) {
  FILE *file = fopen(path, "rb");
  char chunk[4096];
  const char *key = "\"blocks\":[";
  size_t matched = 0;
  size_t got;
  long long count = 0;
  int in_number = 0;
  int state = 0;
  if (!file) {
    return -1;
  }
  while (state < 2 && (got = fread(chunk, 1, sizeof(chunk), file)) > 0) {
    size_t k;
    for (k = 0; k < got && state < 2; k++) {
      char c = chunk[k];
      if (state == 0) {
        matched = c == key[matched] ? matched + 1 : (c == key[0] ? 1 : 0);
        state = key[matched] ? 0 : 1;
      } else if (c == ']') {
        state = 2;
      } else {
        int digit = c >= '0' && c <= '9';
        count += digit && !in_number;
        in_number = digit;
      }
    }
  }
  fclose(file);
  return state == 2 ? count : -1;
}

int riscv_pgo_use(const char *path, IRProgram *program, char *error,
                  size_t error_size) {
  long long expected = rp_expected_blocks(program);
  long long found = rp_file_blocks(path);
  if (found < 0) {
    snprintf(error, error_size,
             "Error: Could not read a usable profile from '%s'\n", path);
    return 0;
  }
  if (found != expected) {
    snprintf(error, error_size,
             "Error: Could not read a usable profile from '%s'\n"
             "Note: it counts %lld blocks and this program has %lld; build "
             "it again with --pgo-gen and rerun it\n",
             path, found, expected);
    return 0;
  }
  if (!ir_pgo_load_profile(path, program)) {
    snprintf(error, error_size,
             "Error: Could not read a usable profile from '%s'\n", path);
    return 0;
  }
  if (!rp_heat_keep(program)) {
    snprintf(error, error_size, "Error: out of memory\n");
    return 0;
  }
  return 1;
}

static void rp_heat_clear(void) {
  size_t k;
  for (k = 0; k < g_rp_heat_count; k++) {
    mettle_free_string(g_rp_heat[k].name);
  }
  free(g_rp_heat);
  g_rp_heat = NULL;
  g_rp_heat_count = 0;
  g_rp_heat_total = 0;
}

static int rp_heat_keep(const IRProgram *program) {
  size_t f;
  rp_heat_clear();
  g_rp_heat = (RpHeat *)calloc(program->function_count + 1, sizeof(RpHeat));
  if (!g_rp_heat) {
    return 0;
  }
  for (f = 0; f < program->function_count; f++) {
    const IRFunction *fn = program->functions[f];
    long long steps;
    if (!rp_counted(fn)) {
      continue;
    }
    steps = ir_pgo_function_body_steps(fn->name);
    g_rp_heat[g_rp_heat_count].name = mettle_strdup(fn->name);
    if (!g_rp_heat[g_rp_heat_count].name) {
      return 0;
    }
    g_rp_heat[g_rp_heat_count++].steps = steps > 0 ? steps : 0;
    g_rp_heat_total += steps > 0 ? steps : 0;
  }
  return 1;
}

int riscv_pgo_objective(const char *name, int current) {
  size_t k;
  for (k = 0; name && k < g_rp_heat_count; k++) {
    if (strcmp(g_rp_heat[k].name, name) != 0) {
      continue;
    }
    if (g_rp_heat[k].steps == 0) {
      return RM_OBJECTIVE_SIZE;
    }
    return g_rp_heat[k].steps * 20 >= g_rp_heat_total &&
                   current != RM_OBJECTIVE_SIZE
               ? RM_OBJECTIVE_SPEED
               : current;
  }
  return current;
}

static int rp_insert_args(IRFunction *fn, size_t at, const char *callee,
                          IROperand *arguments, size_t count,
                          SourceLocation location) {
  IRInstruction call;
  int ok;
  memset(&call, 0, sizeof(call));
  call.op = IR_OP_CALL;
  call.location = location;
  call.text = mettle_strdup(callee);
  if (!call.text) {
    return 0;
  }
  call.argument_count = count;
  call.arguments = count ? arguments : NULL;
  ok = ir_function_insert_instruction(fn, at, &call);
  mettle_free_string(call.text);
  return ok;
}

static SourceLocation rp_first_line(const IRFunction *fn) {
  SourceLocation none = {0, 0, NULL};
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    if (fn->instructions[i].location.line > 0) {
      return fn->instructions[i].location;
    }
  }
  return none;
}

static int rp_time_function(IRFunction *fn, long long id) {
  size_t i;
  fn->profile_id = (uint32_t)id;
  for (i = fn->instruction_count; i-- > 0;) {
    if (fn->instructions[i].op == IR_OP_RETURN &&
        !rp_insert_call(fn, i, "mettle_profile_exit", 0, 0,
                        fn->instructions[i].location)) {
      return 0;
    }
  }
  return rp_insert_call(fn, 0, "mettle_profile_enter", 1, id,
                        fn->instructions[0].location);
}

static int rp_name_function(IRFunction *main_fn, size_t at,
                            const IRFunction *fn, long long id) {
  SourceLocation where = rp_first_line(fn);
  IROperand arguments[4];
  int ok;
  arguments[0] = ir_operand_int(id);
  arguments[1] = ir_operand_string(fn->name);
  arguments[2] = ir_operand_string(where.filename ? where.filename : "?");
  arguments[3] = ir_operand_int((long long)where.line);
  ok = rp_insert_args(main_fn, at, "mettle_profile_name", arguments, 4,
                      main_fn->instructions[0].location);
  ir_operand_destroy(&arguments[1]);
  ir_operand_destroy(&arguments[2]);
  return ok;
}

static int rp_reroute_quit(IRFunction *fn) {
  size_t i;
  if (!fn->name || strncmp(fn->name, "mettle_profile_", 15) == 0) {
    return 1;
  }
  for (i = 0; i < fn->instruction_count; i++) {
    IRInstruction *in = &fn->instructions[i];
    char *text;
    if (in->op != IR_OP_CALL || !rp_is_exit(in->text)) {
      continue;
    }
    text = mettle_strdup("mettle_profile_quit");
    if (!text) {
      return 0;
    }
    mettle_free_string(in->text);
    in->text = text;
  }
  return 1;
}

int riscv_profile_instrument(IRProgram *program, int blocks, char *error,
                             size_t error_size) {
  long long block_total = 0;
  long long timed = 0;
  IRFunction *main_fn = NULL;
  IROperand sizes[2];
  size_t f;
  size_t i;
  for (f = 0; f < program->function_count; f++) {
    IRFunction *fn = program->functions[f];
    if (rp_counted(fn) && strcmp(fn->name, "main") == 0) {
      main_fn = fn;
    }
  }
  if (!main_fn) {
    snprintf(error, error_size,
             "the runtime profile needs a main function to report from");
    return 0;
  }
  for (f = 0; f < program->function_count; f++) {
    IRFunction *fn = program->functions[f];
    if (!rp_counted(fn)) {
      continue;
    }
    if (blocks && !rp_instrument_function(fn, &block_total)) {
      snprintf(error, error_size, "out of memory");
      return 0;
    }
    if (!rp_runtime(fn) && !rp_time_function(fn, timed++)) {
      snprintf(error, error_size, "out of memory");
      return 0;
    }
  }
  for (f = 0; f < program->function_count; f++) {
    IRFunction *fn = program->functions[f];
    if (fn && !rp_reroute_quit(fn)) {
      snprintf(error, error_size, "out of memory");
      return 0;
    }
  }
  for (i = main_fn->instruction_count; i-- > 0;) {
    if (main_fn->instructions[i].op == IR_OP_RETURN &&
        !rp_insert_call(main_fn, i, "mettle_profile_report", 0, 0,
                        main_fn->instructions[i].location)) {
      snprintf(error, error_size, "out of memory");
      return 0;
    }
  }
  timed = 0;
  for (f = 0; f < program->function_count; f++) {
    IRFunction *fn = program->functions[f];
    if (!rp_counted(fn) || rp_runtime(fn)) {
      continue;
    }
    if (!rp_name_function(main_fn, 0, fn, timed++)) {
      snprintf(error, error_size, "out of memory");
      return 0;
    }
  }
  sizes[0] = ir_operand_int(timed);
  sizes[1] = ir_operand_int(block_total);
  if (!rp_insert_args(main_fn, 0, "mettle_profile_begin", sizes, 2,
                      main_fn->instructions[0].location)) {
    snprintf(error, error_size, "out of memory");
    return 0;
  }
  return 1;
}
