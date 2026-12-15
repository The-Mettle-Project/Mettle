#include "type_checker_internal.h"

static int tagged_variant_index(const Type *type, const char *name) {
  for (size_t v = 0; type && type->kind == TYPE_TAGGED_ENUM &&
                     v < type->tagged_variant_count;
       v++) {
    if (type->tagged_variant_names[v] &&
        strcmp(type->tagged_variant_names[v], name) == 0) {
      return (int)v;
    }
  }
  return -1;
}

static void drop_match_arm(ASTNode *statement, MatchStatement *match,
                           size_t index) {
  ASTNode *body = match->arms[index].body;
  size_t kept = 0;
  for (size_t c = 0; c < statement->child_count; c++) {
    if (statement->children[c] != body) {
      statement->children[kept++] = statement->children[c];
    }
  }
  statement->child_count = kept;
  ast_destroy_node(body);
  memmove(&match->arms[index], &match->arms[index + 1],
          (match->arm_count - index - 1) * sizeof(MatchArm));
  match->arm_count--;
}

static void qualify_try_return(const MatchArm *arm, const Type *returned) {
  const Program *block = arm->body && arm->body->type == AST_PROGRAM
                             ? (const Program *)arm->body->data
                             : NULL;
  ASTNode *statement = block && block->declaration_count > 0
                           ? block->declarations[0]
                           : NULL;
  ReturnStatement *ret = statement && statement->type == AST_RETURN_STATEMENT
                             ? (ReturnStatement *)statement->data
                             : NULL;
  char qualified[1024];
  if (!ret || !ret->value) {
    return;
  }
  snprintf(qualified, sizeof(qualified), "%s__%s", returned->name,
           arm->variant_name);
  if (ret->value->type == AST_FUNCTION_CALL) {
    ((CallExpression *)ret->value->data)->function_name =
        (char *)string_intern(qualified);
  } else if (ret->value->type == AST_IDENTIFIER) {
    ((Identifier *)ret->value->data)->name = (char *)string_intern(qualified);
  }
}

static int settle_try(TypeChecker *checker, ASTNode *statement,
                      MatchStatement *match, Type *subject_type) {
  int is_result = tagged_variant_index(subject_type, "Ok") >= 0 &&
                  tagged_variant_index(subject_type, "Err") >= 0;
  int is_option = tagged_variant_index(subject_type, "Some") >= 0 &&
                  tagged_variant_index(subject_type, "None") >= 0;
  const char *failing = is_result ? "Err" : "None";
  const char *written =
      subject_type && subject_type->name
          ? type_written_name(subject_type->name)
          : "unknown";
  Type *returned = checker->current_function
                       ? checker->current_function->data.function.return_type
                       : NULL;
  int failing_at;
  if (!is_result && !is_option) {
    type_checker_set_error_at_location(
        checker, statement->location,
        "'try' takes a Result or an Option, and this value is a '%s'",
        written);
    return 0;
  }
  failing_at = tagged_variant_index(returned, failing);
  if (failing_at < 0) {
    type_checker_set_error_at_location(
        checker, statement->location,
        "'try' returns %s to the caller, so '%s' has to return %s; it returns "
        "'%s'",
        is_result ? "the Err" : "None",
        checker->current_function ? checker->current_function->name : "this",
        is_result ? "a Result" : "an Option",
        returned && returned->name ? type_written_name(returned->name)
                                   : "void");
    return 0;
  }
  if (is_result) {
    Type *given =
        subject_type
            ->tagged_variant_payloads[tagged_variant_index(subject_type, "Err")];
    Type *wanted = returned->tagged_variant_payloads[failing_at];
    if (given != wanted && given && wanted &&
        !type_checker_is_assignable_from(checker, wanted, given, NULL)) {
      type_checker_set_error_at_location(
          checker, statement->location,
          "'try' returns this call's error, a '%s', and '%s' returns errors of "
          "type '%s'; match on the result and convert the error",
          type_written_name(given->name), checker->current_function->name,
          type_written_name(wanted->name));
      return 0;
    }
  }
  for (size_t i = match->arm_count; i > 0; i--) {
    if (tagged_variant_index(subject_type, match->arms[i - 1].variant_name) <
        0) {
      drop_match_arm(statement, match, i - 1);
    } else if (strcmp(match->arms[i - 1].variant_name, failing) == 0) {
      qualify_try_return(&match->arms[i - 1], returned);
    }
  }
  match->is_try = 0;
  return 1;
}

static int arm_names_subject(TypeChecker *checker, const MatchArm *arm,
                             const Type *subject_type) {
  Type *named;
  if (!arm->qualifier || strcmp(arm->qualifier, subject_type->name) == 0 ||
      (subject_type->generic_template_name &&
       strcmp(arm->qualifier, subject_type->generic_template_name) == 0)) {
    return 1;
  }
  named = type_checker_get_type_by_name(checker, arm->qualifier);
  return named == subject_type;
}

int type_checker_check_match_statement(TypeChecker *checker,
                                               ASTNode *statement) {
  MatchStatement *match = (MatchStatement *)statement->data;
  void *arms_join = checker->arms_join;
  checker->arms_join = NULL;
  if (!match || !match->expression) {
    type_checker_set_error_at_location(checker, statement->location,
                                       "Invalid match statement");
    return 0;
  }

  Type *subject_type = type_checker_infer_type(checker, match->expression);
  if (!subject_type)
    return 0;
  if (type_checker_reject_comptime_escape(checker, match->expression->location,
                                          subject_type)) {
    return 0;
  }

  if (match->is_try && !settle_try(checker, statement, match, subject_type)) {
    return 0;
  }

  if (subject_type->kind != TYPE_TAGGED_ENUM) {
    type_checker_set_error_at_location(
        checker, match->expression->location,
        "match expression must be a tagged enum type, got '%s'",
        subject_type->name);
    return 0;
  }

  int seen_default = 0;
  int *covered = calloc(subject_type->tagged_variant_count, sizeof(int));
  if (!covered) {
    type_checker_set_error_at_location(checker, statement->location,
                                       "Out of memory in match");
    return 0;
  }

  int arm_failed = 0;
  for (size_t i = 0; i < match->arm_count; i++) {
    MatchArm *arm = &match->arms[i];

    if (arm->is_default) {
      seen_default = 1;
    } else {
      int variant_idx = tagged_variant_index(subject_type, arm->variant_name);
      if (!arm_names_subject(checker, arm, subject_type)) {
        type_checker_set_error_at_location(
            checker, statement->location,
            "This match reads a '%s', and 'case %s.%s' names another type",
            type_written_name(subject_type->name), arm->qualifier,
            arm->variant_name);
        free(covered);
        return 0;
      }
      if (variant_idx < 0) {
        type_checker_set_error_at_location(
            checker, statement->location,
            "Unknown variant '%s' for type '%s' in match",
            arm->variant_name, subject_type->name);
        free(covered);
        return 0;
      }
      if (covered[variant_idx]) {
        type_checker_set_error_at_location(
            checker, statement->location,
            "Duplicate match arm for variant '%s'", arm->variant_name);
        free(covered);
        return 0;
      }
      covered[variant_idx] = 1;

      if (arm->binding_name) {
        Type *payload =
            subject_type->tagged_variant_payloads[variant_idx];
        if (!payload) {
          type_checker_set_error_at_location(
              checker, statement->location,
              "Variant '%s' carries no payload but binding '%s' was given",
              arm->variant_name, arm->binding_name);
          free(covered);
          return 0;
        }
        size_t carried = payload->variant_values ? payload->variant_values : 1;
        size_t bound = arm->binding_count;
        if (bound != 0 && bound != carried) {
          type_checker_set_error_at_location(
              checker, statement->location,
              "Variant '%s' carries %zu value%s, and this pattern binds %zu",
              arm->variant_name, carried, carried == 1 ? "" : "s", bound);
          free(covered);
          return 0;
        }
        if (!symbol_table_enter_scope(checker->symbol_table, SCOPE_BLOCK)) {
          type_checker_set_error_at_location(
              checker, statement->location,
              "Out of memory while entering match binding scope");
          free(covered);
          return 0;
        }
        Symbol *binding =
            symbol_create(arm->binding_name, SYMBOL_VARIABLE, payload);
        if (binding) {
          binding->is_initialized = 1;
          symbol_table_declare(checker->symbol_table, binding);
        }
        size_t arm_depth = type_checker_guard_depth(checker);
        type_checker_push_payload_facts(checker, match->expression,
                                        variant_idx, arm->binding_name,
                                        payload);
        type_checker_join_arm(checker, arms_join, arm->body);
        int ok = arm->body ? type_checker_check_statement(checker, arm->body)
                           : 1;
        type_checker_pop_guards(checker, arm_depth);
        symbol_table_exit_scope(checker->symbol_table);
        if (!ok) {
          arm_failed = 1;
        }
        continue;
      }
    }

    type_checker_join_arm(checker, arms_join, arm->body);
    if (arm->body && !type_checker_check_statement(checker, arm->body)) {
      arm_failed = 1;
    }
  }
  if (arm_failed) {
    free(covered);
    return 0;
  }

  if (!seen_default) {
    for (size_t v = 0; v < subject_type->tagged_variant_count; v++) {
      if (!covered[v]) {
        type_checker_set_error_at_location(
            checker, statement->location,
            "Non-exhaustive match on '%s': variant '%s' not covered; "
            "add a 'case %s:' arm or a 'default:' arm",
            subject_type->name,
            subject_type->tagged_variant_names[v]
                ? subject_type->tagged_variant_names[v]
                : "?",
            subject_type->tagged_variant_names[v]
                ? subject_type->tagged_variant_names[v]
                : "?");
        free(covered);
        return 0;
      }
    }
  }

  free(covered);
  return 1;
}
