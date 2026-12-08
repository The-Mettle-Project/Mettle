#include "ir_leak_record.h"
#include "optimizer/ir_optimize_internal.h"
#include "../common.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
  LEAK_NONE,
  LEAK_NEW,
  LEAK_SIZE,
  LEAK_PRODUCT,
  LEAK_REALLOC,
  LEAK_FREE,
  LEAK_STRING,
  LEAK_STRING_FREE
} LeakKind;

typedef struct {
  char *stdlib;
  long long next_site;
  unsigned next_temp;
  MtlcType *cstring;
  MtlcType *word;
  MtlcType *string;
  MtlcType *pointer;
  size_t sites;
} LeakPass;

typedef struct {
  long long site;
  const char *kind;
  char file[1024];
  long long line;
  const char *function;
  int user;
} LeakSite;

static const char *leak_display_name(const char *name) {
  const char *p = name ? name : "?";
  while (strncmp(p, "__import_", 9) == 0) {
    const char *rest = p + 9;
    while (*rest && *rest != '_') {
      rest++;
    }
    if (*rest != '_') {
      break;
    }
    p = rest + 1;
  }
  return p;
}

static void leak_normalize(const char *path, char *out, size_t capacity) {
  size_t n = 0;
  for (; path && path[n] && n + 1 < capacity; n++) {
    out[n] = path[n] == '\\' ? '/' : path[n];
  }
  out[n] = '\0';
}

static int leak_prefix(const char *path, const char *prefix) {
  size_t n = strlen(prefix);
  for (size_t i = 0; i < n; i++) {
    if (!path[i] || tolower((unsigned char)path[i]) !=
                        tolower((unsigned char)prefix[i])) {
      return 0;
    }
  }
  return path[n] == '/';
}

static int leak_is_std(const LeakPass *pass, const char *path) {
  char normal[1024];
  leak_normalize(path, normal, sizeof(normal));
  if (strncmp(normal, "std/", 4) == 0) {
    return 1;
  }
  return pass->stdlib && pass->stdlib[0] && leak_prefix(normal, pass->stdlib);
}

static void leak_file_text(const LeakPass *pass, const char *path, char *out,
                           size_t capacity) {
  char normal[1024];
  leak_normalize(path ? path : "?", normal, sizeof(normal));
  if (pass->stdlib && pass->stdlib[0] && leak_prefix(normal, pass->stdlib)) {
    snprintf(out, capacity, "%s", normal + strlen(pass->stdlib) + 1);
    return;
  }
  snprintf(out, capacity, "%s", normal);
}

static LeakKind leak_classify(const IRInstruction *insn) {
  if (insn->op == IR_OP_NEW) {
    return LEAK_NEW;
  }
  if (insn->op != IR_OP_CALL || !insn->text) {
    return LEAK_NONE;
  }
  const char *name = leak_display_name(insn->text);
  size_t count = insn->argument_count;
  if (count == 1 && strcmp(name, "malloc") == 0) {
    return LEAK_SIZE;
  }
  if (count == 2 && strcmp(name, "calloc") == 0) {
    return LEAK_PRODUCT;
  }
  if (count == 2 && strcmp(name, "realloc") == 0) {
    return LEAK_REALLOC;
  }
  if (count == 1 && (strcmp(name, "free") == 0 ||
                     strcmp(name, "__closure_free") == 0)) {
    return LEAK_FREE;
  }
  if (count == 1 && strcmp(name, "mettle_string_free") == 0) {
    return LEAK_STRING_FREE;
  }
  if (strcmp(name, "mettle_string_concat") == 0 ||
      (strncmp(name, "mettle_string_from_", 19) == 0 &&
       strcmp(name, "mettle_string_from_bool") != 0)) {
    return LEAK_STRING;
  }
  return LEAK_NONE;
}

static const char *leak_kind_text(LeakKind kind, const IRInstruction *insn) {
  switch (kind) {
  case LEAK_NEW:
    return "new";
  case LEAK_SIZE:
    return "malloc";
  case LEAK_PRODUCT:
    return "calloc";
  case LEAK_REALLOC:
    return "realloc";
  case LEAK_STRING:
    return "a built string";
  default:
    return "call";
  }
}

static int leak_tags_call(const IRInstruction *insn) {
  if (insn->op == IR_OP_CALL_INDIRECT) {
    return 1;
  }
  if (insn->op != IR_OP_CALL || !insn->text) {
    return 0;
  }
  const char *name = leak_display_name(insn->text);
  return strncmp(name, "mettle_", 7) != 0 && strncmp(name, "@@", 2) != 0 &&
         strncmp(name, "__mtl", 5) != 0;
}

static int leak_emit_call(IRInstructionVector *out, SourceLocation location,
                          const char *callee, const IROperand *arguments,
                          MtlcType *const *types, size_t count) {
  IRInstruction insn = {0};
  insn.op = IR_OP_CALL;
  insn.location = location;
  insn.text = mettle_strdup(callee);
  insn.arguments = calloc(count, sizeof(IROperand));
  insn.argument_types = calloc(count, sizeof(MtlcType *));
  if (!insn.text || !insn.arguments || !insn.argument_types) {
    ir_instruction_destroy_storage(&insn);
    return 0;
  }
  insn.argument_count = count;
  for (size_t i = 0; i < count; i++) {
    insn.argument_types[i] = types[i];
    if (!ir_operand_clone(&arguments[i], &insn.arguments[i])) {
      ir_instruction_destroy_storage(&insn);
      return 0;
    }
  }
  if (!ir_instruction_vector_append_move(out, &insn)) {
    ir_instruction_destroy_storage(&insn);
    return 0;
  }
  return 1;
}

static size_t leak_site_operands(const LeakPass *pass, const LeakSite *site,
                                 IROperand *arguments, MtlcType **types,
                                 int with_kind, int with_user) {
  size_t n = 0;
  arguments[n] = ir_operand_int(site->site);
  types[n++] = pass->word;
  if (with_kind) {
    arguments[n] = ir_operand_string(site->kind);
    types[n++] = pass->cstring;
  }
  arguments[n] = ir_operand_string(site->file);
  types[n++] = pass->cstring;
  arguments[n] = ir_operand_int(site->line);
  types[n++] = pass->word;
  arguments[n] = ir_operand_string(site->function);
  types[n++] = pass->cstring;
  if (with_user) {
    arguments[n] = ir_operand_int(site->user);
    types[n++] = pass->word;
  }
  return n;
}

static void leak_destroy_operands(IROperand *arguments, size_t count) {
  for (size_t i = 0; i < count; i++) {
    ir_operand_destroy(&arguments[i]);
  }
}

static int leak_emit_note(LeakPass *pass, IRInstructionVector *out,
                          const LeakSite *site, const char *callee,
                          const IROperand *lead, MtlcType *const *lead_types,
                          size_t lead_count, SourceLocation location) {
  IROperand arguments[12];
  MtlcType *types[12];
  size_t n = 0;
  for (size_t i = 0; i < lead_count; i++) {
    if (!ir_operand_clone(&lead[i], &arguments[n])) {
      leak_destroy_operands(arguments, n);
      return 0;
    }
    types[n++] = lead_types[i];
  }
  n += leak_site_operands(pass, site, arguments + n, types + n, 1, 1);
  int ok = leak_emit_call(out, location, callee, arguments, types, n);
  leak_destroy_operands(arguments, n);
  pass->sites++;
  return ok;
}

static IROperand leak_fresh_temp(LeakPass *pass) {
  char name[64];
  snprintf(name, sizeof(name), "%%.leak%u", pass->next_temp++);
  return ir_operand_temp(name);
}

static int leak_emit_assign(IRInstructionVector *out, SourceLocation location,
                            const IROperand *dest, const IROperand *source) {
  IRInstruction insn = {0};
  insn.op = IR_OP_ASSIGN;
  insn.location = location;
  if (!ir_operand_clone(dest, &insn.dest) ||
      !ir_operand_clone(source, &insn.lhs) ||
      !ir_instruction_vector_append_move(out, &insn)) {
    ir_instruction_destroy_storage(&insn);
    return 0;
  }
  return 1;
}

static IROperand leak_new_size(const IRInstruction *insn) {
  if (insn->rhs.kind == IR_OPERAND_NONE ||
      (insn->rhs.kind == IR_OPERAND_INT && insn->rhs.int_value <= 0)) {
    return ir_operand_int(8);
  }
  return ir_operand_copy(&insn->rhs);
}

static int leak_after(LeakPass *pass, IRInstructionVector *out, LeakKind kind,
                      const IRInstruction *insn, const LeakSite *site,
                      const IROperand *held) {
  IROperand lead[3];
  MtlcType *types[3];
  int ok;
  switch (kind) {
  case LEAK_NEW:
    lead[0] = insn->dest;
    lead[1] = ir_operand_int(1);
    lead[2] = leak_new_size(insn);
    types[0] = pass->pointer;
    types[1] = pass->word;
    types[2] = pass->word;
    ok = leak_emit_note(pass, out, site, "mettle_leak_note", lead, types, 3,
                        insn->location);
    ir_operand_destroy(&lead[2]);
    return ok;
  case LEAK_SIZE:
  case LEAK_PRODUCT:
    lead[0] = insn->dest;
    lead[1] = kind == LEAK_SIZE ? ir_operand_int(1) : insn->arguments[0];
    lead[2] = kind == LEAK_SIZE ? insn->arguments[0] : insn->arguments[1];
    types[0] = pass->pointer;
    types[1] = pass->word;
    types[2] = pass->word;
    return leak_emit_note(pass, out, site, "mettle_leak_note", lead, types, 3,
                          insn->location);
  case LEAK_REALLOC:
    lead[0] = *held;
    lead[1] = insn->dest;
    lead[2] = insn->arguments[1];
    types[0] = pass->pointer;
    types[1] = pass->pointer;
    types[2] = pass->word;
    return leak_emit_note(pass, out, site, "mettle_leak_moved", lead, types,
                          3, insn->location);
  case LEAK_STRING:
    lead[0] = insn->dest;
    types[0] = pass->string;
    return leak_emit_note(pass, out, site, "mettle_leak_note_string", lead,
                          types, 1, insn->location);
  default:
    return 1;
  }
}

static int leak_before(LeakPass *pass, IRInstructionVector *out, LeakKind kind,
                       IRInstruction *insn, const LeakSite *site,
                       IROperand *held) {
  MtlcType *type;
  switch (kind) {
  case LEAK_FREE:
    type = pass->pointer;
    return leak_emit_call(out, insn->location, "mettle_leak_drop",
                          &insn->arguments[0], &type, 1);
  case LEAK_STRING_FREE:
    type = pass->string;
    return leak_emit_call(out, insn->location, "mettle_leak_drop_string",
                          &insn->arguments[0], &type, 1);
  case LEAK_REALLOC:
    *held = leak_fresh_temp(pass);
    return held->name &&
           leak_emit_assign(out, insn->location, held, &insn->arguments[0]);
  default:
    break;
  }
  if (kind == LEAK_NONE && site->user && leak_tags_call(insn)) {
    IROperand arguments[4];
    MtlcType *types[4];
    size_t n = leak_site_operands(pass, site, arguments, types, 0, 0);
    int ok = leak_emit_call(out, insn->location, "mettle_leak_from", arguments,
                            types, n);
    leak_destroy_operands(arguments, n);
    return ok;
  }
  return 1;
}

static int leak_skips_function(const IRFunction *fn) {
  const char *name = leak_display_name(fn->name);
  return fn->instruction_count == 0 || fn->is_rule || fn->rewrite_role ||
         fn->is_naked || strncmp(name, "mettle_leak_", 12) == 0 ||
         (fn->location.filename &&
          (mettle_path_find(fn->location.filename, "std/rt/") ||
           mettle_path_find(fn->location.filename, "std\\rt\\") ||
           mettle_path_find(fn->location.filename, "std/board/")));
}

static int leak_emit_report(IRInstructionVector *out, SourceLocation location) {
  IRInstruction insn = {0};
  insn.op = IR_OP_CALL;
  insn.location = location;
  insn.text = mettle_strdup("mettle_leak_report");
  if (!insn.text || !ir_instruction_vector_append_move(out, &insn)) {
    ir_instruction_destroy_storage(&insn);
    return 0;
  }
  return 1;
}

static int leak_instrument_function(LeakPass *pass, IRFunction *fn) {
  int user = !leak_is_std(pass, fn->location.filename);
  int entry = fn->name && strcmp(fn->name, "main") == 0;
  char function[256];
  ir_display_name(fn->name, function, sizeof(function));
  IRInstructionVector out = {0};
  if (!ir_instruction_vector_reserve(&out, fn->instruction_count * 2 + 16)) {
    return 0;
  }
  for (size_t i = 0; i < fn->instruction_count; i++) {
    IRInstruction *insn = &fn->instructions[i];
    LeakKind kind = leak_classify(insn);
    LeakSite site;
    IROperand held = ir_operand_none();
    int tagged = kind == LEAK_NONE && user && leak_tags_call(insn);
    int ok = 1;
    if (kind != LEAK_NONE || tagged) {
      site.site = ++pass->next_site;
      site.kind = leak_kind_text(kind, insn);
      leak_file_text(pass, insn->location.filename ? insn->location.filename
                                                   : fn->location.filename,
                     site.file, sizeof(site.file));
      site.line = (long long)insn->location.line;
      site.function = function;
      site.user = user;
      if ((kind == LEAK_SIZE || kind == LEAK_PRODUCT ||
           kind == LEAK_REALLOC || kind == LEAK_STRING) &&
          insn->dest.kind == IR_OPERAND_NONE) {
        insn->dest = leak_fresh_temp(pass);
        ok = insn->dest.name != NULL;
      }
      ok = ok && leak_before(pass, &out, kind, insn, &site, &held);
    }
    if (entry && insn->op == IR_OP_RETURN) {
      ok = ok && leak_emit_report(&out, insn->location);
    }
    IRInstruction moved = *insn;
    ok = ok && ir_instruction_vector_append_move(&out, insn);
    if (ok && kind != LEAK_NONE) {
      ok = leak_after(pass, &out, kind, &moved, &site, &held);
    }
    ir_operand_destroy(&held);
    if (!ok) {
      ir_instruction_vector_destroy(&out);
      return 0;
    }
  }
  if (!ir_function_replace_instructions(fn, &out)) {
    ir_instruction_vector_destroy(&out);
    return 0;
  }
  ir_function_clear_cfg(fn);
  return 1;
}

static char *leak_stdlib_root(const IRProgram *program) {
  static const char suffix[] = "/std/rt/leaks.mettle";
  char normal[1024];
  for (size_t i = 0; i < program->function_count; i++) {
    const IRFunction *fn = program->functions[i];
    if (!fn || !fn->name || !fn->location.filename ||
        strcmp(leak_display_name(fn->name), "mettle_leak_note") != 0) {
      continue;
    }
    leak_normalize(fn->location.filename, normal, sizeof(normal));
    size_t n = strlen(normal);
    if (n < sizeof(suffix) - 1 ||
        strcmp(normal + n - (sizeof(suffix) - 1), suffix) != 0) {
      return NULL;
    }
    normal[n - (sizeof(suffix) - 1)] = '\0';
    return mettle_strdup(normal);
  }
  return NULL;
}

int ir_leak_record_instrument(IRProgram *program, size_t *out_sites) {
  LeakPass pass;
  memset(&pass, 0, sizeof(pass));
  if (out_sites) {
    *out_sites = 0;
  }
  if (!program) {
    return 1;
  }
  pass.stdlib = leak_stdlib_root(program);
  if (!pass.stdlib) {
    fprintf(stderr, "Error: --leaks could not find its runtime module "
                    "std/rt/leaks in the standard library\n");
    return 0;
  }
  pass.cstring = ir_program_lookup_type(program, "cstring");
  pass.word = ir_program_lookup_type(program, "int64");
  pass.string = ir_program_lookup_type(program, "string");
  pass.pointer = ir_program_lookup_type(program, "rawptr");
  if (!pass.pointer) {
    pass.pointer = pass.word;
  }
  int ok = 1;
  for (size_t i = 0; ok && i < program->function_count; i++) {
    IRFunction *fn = program->functions[i];
    if (fn && !leak_skips_function(fn)) {
      ok = leak_instrument_function(&pass, fn);
    }
  }
  free(pass.stdlib);
  if (out_sites) {
    *out_sites = pass.sites;
  }
  return ok;
}
