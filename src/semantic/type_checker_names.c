#include "type_checker_internal.h"
#include "monomorphize.h"

static const char *declaration_name(const ASTNode *decl) {
  if (!decl || !decl->data) {
    return NULL;
  }
  switch (decl->type) {
  case AST_FUNCTION_DECLARATION:
    return ((const FunctionDeclaration *)decl->data)->name;
  case AST_STRUCT_DECLARATION:
    return ((const StructDeclaration *)decl->data)->name;
  case AST_ENUM_DECLARATION:
    return ((const EnumDeclaration *)decl->data)->name;
  case AST_TYPE_DECLARATION:
    return ((const TypeDeclaration *)decl->data)->name;
  case AST_VAR_DECLARATION:
    return ((const VarDeclaration *)decl->data)->name;
  default:
    return NULL;
  }
}

static size_t declared_name_slot(const TypeChecker *checker,
                                 const char *name) {
  size_t mask = checker->declared_name_slots - 1;
  size_t at = mettle_fnv1a_hash(name) & mask;
  while (checker->declared_names[at] &&
         strcmp(checker->declared_names[at], name) != 0) {
    at = (at + 1) & mask;
  }
  return at;
}

void type_checker_note_declared_names(TypeChecker *checker,
                                      const Program *program) {
  size_t slots = 64;
  while (slots < program->declaration_count * 2 + 2) {
    slots *= 2;
  }
  free((void *)checker->declared_names);
  checker->declared_names = calloc(slots, sizeof(char *));
  checker->declared_name_slots = checker->declared_names ? slots : 0;
  for (size_t i = 0; checker->declared_names && i < program->declaration_count;
       i++) {
    const char *name = declaration_name(program->declarations[i]);
    if (name) {
      checker->declared_names[declared_name_slot(checker, name)] =
          string_intern(name);
    }
  }
}

int type_checker_name_is_declared(const TypeChecker *checker,
                                  const char *name) {
  return checker->declared_name_slots > 0 && name &&
         checker->declared_names[declared_name_slot(checker, name)] != NULL;
}

int type_checker_declare_enum_constant(TypeChecker *checker, Type *enum_type,
                                       const char *bare_name,
                                       long long value) {
  Symbol *existing;
  Symbol *symbol;
  if (type_checker_name_is_declared(checker, bare_name)) {
    return 1;
  }
  existing = symbol_table_lookup_current_scope(checker->symbol_table,
                                               bare_name);
  if (existing) {
    if (existing->kind == SYMBOL_CONSTANT && existing->type != enum_type) {
      existing->shared_with = enum_type;
    }
    return 1;
  }
  symbol = symbol_create(bare_name, SYMBOL_CONSTANT, enum_type);
  if (!symbol) {
    return 0;
  }
  symbol->data.constant.value = value;
  symbol->is_initialized = 1;
  symbol_table_insert(checker->symbol_table, symbol);
  return 1;
}

Symbol *symbol_table_enum_constructor(SymbolTable *table, const Type *enum_type,
                                      const char *variant) {
  char qualified[1024];
  Symbol *symbol;
  if (!table || !enum_type || !enum_type->name || !variant ||
      snprintf(qualified, sizeof(qualified), "%s__%s", enum_type->name,
               variant) >= (int)sizeof(qualified)) {
    return NULL;
  }
  symbol = symbol_table_lookup(table, qualified);
  return symbol && symbol->kind == SYMBOL_TAGGED_ENUM_CONSTRUCTOR ? symbol
                                                                  : NULL;
}

static int same_place(SourceLocation a, SourceLocation b) {
  return a.line == b.line && a.column == b.column &&
         (a.filename == b.filename ||
          (a.filename && b.filename && strcmp(a.filename, b.filename) == 0));
}

void type_checker_note_other_declaration(TypeChecker *checker,
                                         SourceLocation location,
                                         const char *name) {
  const Program *program =
      checker->module_program ? (const Program *)checker->module_program->data
                              : NULL;
  Scope *scope = symbol_table_get_current_scope(checker->symbol_table);
  if (!checker->error_reporter || !scope || scope->type != SCOPE_GLOBAL) {
    return;
  }
  for (size_t i = 0; program && i < program->declaration_count; i++) {
    const ASTNode *decl = program->declarations[i];
    const char *other = declaration_name(decl);
    if (!other || strcmp(other, name) != 0 ||
        same_place(decl->location, location)) {
      continue;
    }
    char note[512];
    SourceSpan span = source_span_from_location(decl->location, strlen(name));
    snprintf(note, sizeof(note), "'%s' is also declared here", name);
    error_reporter_add_note_of_span(checker->error_reporter, span, note);
    return;
  }
}
