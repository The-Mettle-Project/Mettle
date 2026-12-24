#ifndef TYPE_CHECKER_INTERNAL_H
#define TYPE_CHECKER_INTERNAL_H

#include "type_checker.h"
#include "common.h"
#include "error/error_reporter.h"
#include "string_intern.h"
#include "symbol_table.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct TrackedBufferExtent {
  char *name;
  long long byte_count;
  long long known_alignment;
  int scope_depth;
  struct TrackedBufferExtent *next;
} TrackedBufferExtent;

int type_checker_function_exists(TypeChecker *checker, const char *name);
const char *type_checker_find_method(TypeChecker *checker,
                                     const char *type_name, const char *method,
                                     const char *suffix, const char *from_file,
                                     const char **hidden_in);
int type_checker_type_has_methods(const Type *type);
int type_checker_settle_overload(TypeChecker *checker, ASTNode *expression,
                                 CallExpression *call);
int type_checker_settle_overload_name(TypeChecker *checker, Identifier *name,
                                      SourceLocation location);
int type_checker_apply_operator(TypeChecker *checker, ASTNode *expression);
void type_checker_note_operators(TypeChecker *checker, const Program *program);

void type_checker_note_declared_names(TypeChecker *checker,
                                      const Program *program);
int type_checker_name_is_declared(const TypeChecker *checker,
                                  const char *name);
int type_checker_declare_enum_constant(TypeChecker *checker, Type *enum_type,
                                       const char *bare_name, long long value);
void type_checker_note_other_declaration(TypeChecker *checker,
                                         SourceLocation location,
                                         const char *name);

void type_checker_bake_local_sizes(TypeChecker *checker, char **type_text);
int type_checker_explain_bad_array(TypeChecker *checker, const char *name,
                                   char *out, size_t out_size);
Type *type_checker_parse_array_type(TypeChecker *checker,
                                           const char *name);

int type_checker_ensure_multi_return_type(TypeChecker *checker,
                                          FunctionDeclaration *function,
                                          SourceLocation location);

Type *type_checker_pointer_to(TypeChecker *checker, Type *base);
Type *type_checker_element_ref_to(TypeChecker *checker, Type *base);
int type_checker_takes_null(const Type *type, ASTNode *value);
int type_checker_is_float_literal_tree(const ASTNode *node);
int type_checker_adopt_float_literal(TypeChecker *checker, ASTNode *literal,
                                     Type **literal_type, Type *partner);

Type *type_checker_slice_of(TypeChecker *checker, Type *element);
Type *type_checker_view_of(TypeChecker *checker, Type *element, size_t rank);

Type *type_checker_device_pointer_to(TypeChecker *checker, Type *base,
                                     unsigned char space, size_t align,
                                     const char *qualifiers);
Type *type_checker_device_slice_of(TypeChecker *checker, Type *element,
                                   unsigned char space, size_t align,
                                   const char *qualifiers);
Type *type_checker_device_view_of(TypeChecker *checker, Type *element,
                                  size_t rank, unsigned char space,
                                  size_t align, const char *qualifiers);
Type *type_checker_static_view_of(TypeChecker *checker, Type *element,
                                  const char *name, const size_t *extents,
                                  size_t rank);
size_t type_checker_split_view_layout(const char *name, size_t length,
                                      unsigned char *layout,
                                      unsigned short *parameter);
size_t type_checker_split_device_qualifiers(const char *name, size_t length,
                                            unsigned char *space,
                                            size_t *align);
const char *type_checker_device_space_word(unsigned char space);
unsigned char type_checker_lvalue_device_space(TypeChecker *checker,
                                               ASTNode *node);
size_t type_checker_address_alignment(TypeChecker *checker, ASTNode *expression,
                                      int depth);
size_t type_checker_expression_multiple_of(TypeChecker *checker,
                                           ASTNode *expression, int depth);

int type_checker_expression_surely_varies(TypeChecker *checker,
                                          ASTNode *expression, int depth);
int type_checker_expression_is_uniform(TypeChecker *checker,
                                       ASTNode *expression, const char **why);
int type_checker_expression_is_warp_uniform(TypeChecker *checker,
                                            ASTNode *expression);
int type_checker_predicate_is_uniform(ASTNode *predicate, const char *binding);
int type_checker_check_conflict_free(TypeChecker *checker, ASTNode *statement);
void type_checker_set_gpu_type_report(int enabled);
void type_checker_note_device_type(TypeChecker *checker, const char *binding,
                                   const Type *type, SourceLocation where);
void type_checker_note_device_type_in(TypeChecker *checker,
                                      const char *binding, const Type *type,
                                      unsigned char space_hint,
                                      SourceLocation where);
void type_checker_print_gpu_type_report(FILE *out);
long long type_checker_view_element_offset(const Type *view, long long row,
                                           long long column);
int type_checker_module_has_kernel(TypeChecker *checker);
Symbol *type_checker_declare_gpu_intrinsic(TypeChecker *checker,
                                           const char *name);
int type_checker_check_gpu_intrinsic_declaration(TypeChecker *checker,
                                                 ASTNode *declaration,
                                                 FunctionDeclaration *decl,
                                                 Type *return_type);
int type_checker_static_view_index_is_bounded(TypeChecker *checker,
                                              ASTNode *index, size_t extent);
ASTNode *type_checker_declared_type_template(const char *name);
void type_checker_reset_declared_type_templates(void);
const Type *type_checker_layout_that_cannot_cross(const Type *type,
                                                  int in_memory, int depth);
Type *type_checker_instantiate_declared_type(TypeChecker *checker,
                                             const char *base_name,
                                             const char *argument_text);
Type *type_checker_volatile_of(TypeChecker *checker, Type *base);
Type *type_checker_parse_pointer_type(TypeChecker *checker,
                                             const char *name);

int type_checker_types_equal(const Type *lhs, const Type *rhs);
int type_checker_string_into(TypeChecker *checker, Type *dest, Type *src,
                             ASTNode *value);
const char *type_checker_string_into_callee(TypeChecker *checker,
                                            ASTNode *value);
int type_checker_string_view_of(TypeChecker *checker, Type *src,
                                ASTNode *value, int temporaries);

int type_checker_is_cstring_type(const Type *type);
int type_checker_is_rawptr_type(const Type *type);

int type_checker_is_lvalue_expression(ASTNode *expression);

int type_checker_eval_integer_constant_with_checker(TypeChecker *checker,
                                                           ASTNode *expression,
                                                           long long *out_value);

int type_checker_eval_float_constant_with_checker(TypeChecker *checker,
                                                  ASTNode *expression,
                                                  double *out_value);

int type_checker_check_function_memory(TypeChecker *checker,
                                       ASTNode *declaration);

int type_checker_check_program_memory(TypeChecker *checker, ASTNode *program);

int type_checker_eval_integer_constant(ASTNode *expression,
                                              long long *out_value);

Type *type_checker_resolve_sizeof_argument(TypeChecker *checker,
                                                  CallExpression *call,
                                                  SourceLocation location);

Type *type_checker_resolve_typeof_argument(TypeChecker *checker,
                                           CallExpression *call,
                                           SourceLocation location);

int type_checker_eval_offsetof(TypeChecker *checker, CallExpression *call,
                               SourceLocation location, long long *out_offset);

int type_checker_eval_fieldof(TypeChecker *checker, CallExpression *call,
                              SourceLocation location,
                              ComptimeValue *out_value);

const char *type_checker_fold_import_str(TypeChecker *checker,
                                         ASTNode *expression, char *why,
                                         size_t why_size);
int type_checker_eval_layoutof(TypeChecker *checker, CallExpression *call,
                               SourceLocation location, long long *out_digest);

int type_checker_eval_comptime(TypeChecker *checker, ASTNode *expression,
                               ComptimeValue *out_value);

Type *type_checker_type_value(TypeChecker *checker, Type *referred,
                              ASTNode *expression);

Type *type_checker_field_value(TypeChecker *checker, Type *owner,
                               uint32_t field_index, ASTNode *expression);

int type_checker_validate_rule_signature(TypeChecker *checker,
                                         ASTNode *declaration,
                                         FunctionDeclaration *func_decl,
                                         Type **param_types,
                                         Type *return_type);

int type_checker_validate_static_assert(TypeChecker *checker,
                                               CallExpression *call,
                                               SourceLocation location);

void type_checker_buffer_extent_clear(TypeChecker *checker);

void type_checker_buffer_extent_exit_scope(TypeChecker *checker,
                                                  int scope_depth);

TrackedBufferExtent *
type_checker_buffer_extent_find(TypeChecker *checker, const char *name);

int type_checker_buffer_extent_declare(TypeChecker *checker,
                                              const char *name,
                                              long long byte_count,
                                              long long known_alignment);

int type_checker_buffer_extent_set(TypeChecker *checker, const char *name,
                                          long long byte_count,
                                          long long known_alignment);

long long type_checker_default_heap_alignment(void);

long long
type_checker_extract_allocation_call_alignment(CallExpression *call);

long long type_checker_known_alignment_after_offset(long long base_align,
                                                           long long offset);

const char *type_checker_extract_identifier_name(ASTNode *expression);

long long
type_checker_extract_allocation_call_extent(CallExpression *call);

long long type_checker_extract_known_buffer_extent(TypeChecker *checker,
                                                          ASTNode *expression);

long long
type_checker_extract_known_pointer_alignment(TypeChecker *checker,
                                             ASTNode *expression);

void type_checker_sign_compare_quiet(int delta);
void type_checker_warn_mixed_sign_compare(TypeChecker *checker,
                                          SourceLocation location,
                                          const char *op, ASTNode *left,
                                          Type *left_type,
                                          ASTNode *right, Type *right_type);
void type_checker_warn_mixed_sign_arithmetic(TypeChecker *checker,
                                             SourceLocation location,
                                             const char *op, ASTNode *left,
                                             Type *left_type, ASTNode *right,
                                             Type *right_type);
void type_checker_check_call_loop_bounds(TypeChecker *checker,
                                         CallExpression *call,
                                         Symbol *func_symbol,
                                         SourceLocation call_location);
int type_checker_reject_known_zero_divisor(TypeChecker *checker,
                                           const char *op,
                                           BinaryExpression *binary,
                                           Type *right_type);
void type_checker_warn_self_assignment(TypeChecker *checker, ASTNode *statement,
                                       Assignment *assignment);
void type_checker_warn_integer_division(TypeChecker *checker, Type *target,
                                        ASTNode *value);
void type_checker_warn_unconditional_recursion(TypeChecker *checker,
                                               ASTNode *declaration,
                                               FunctionDeclaration *func);
void type_checker_range_test_depth(int delta);
void type_checker_warn_decided_compare(TypeChecker *checker,
                                       SourceLocation location, const char *op,
                                       ASTNode *left, Type *left_type,
                                       ASTNode *right, Type *right_type);
void type_checker_warn_pointer_integer_round_trip(TypeChecker *checker,
                                                 ASTNode *expression,
                                                 CastExpression *cast_expr,
                                                 Type *target_type);
void type_checker_warn_potential_misaligned_cast(TypeChecker *checker,
                                                        ASTNode *expression,
                                                        CastExpression *cast_expr,
                                                        Type *target_type);

void type_checker_warn_recv_buffer_bounds(TypeChecker *checker,
                                                 CallExpression *call);

int type_checker_ast_contains_value_scope(ASTNode *node);
int type_checker_ast_contains_node_type(ASTNode *node,
                                               ASTNodeType target_type);

int type_checker_is_null_pointer_constant(ASTNode *expression);

int type_checker_type_accepts_null_pointer(const Type *type);

void type_checker_init_tracker_reset(TypeChecker *checker);

int type_checker_init_tracker_ensure_var_capacity(TypeChecker *checker);

int
type_checker_init_tracker_ensure_scope_capacity(TypeChecker *checker);

int type_checker_init_tracker_enter_scope(TypeChecker *checker);

void type_checker_init_tracker_exit_scope(TypeChecker *checker);

int type_checker_init_tracker_declare(TypeChecker *checker,
                                             const char *name,
                                             int initialized);

long long type_checker_init_tracker_find(TypeChecker *checker,
                                                const char *name);

int type_checker_init_tracker_is_initialized(TypeChecker *checker,
                                                    const char *name,
                                                    int *known);

void type_checker_init_tracker_set_initialized(TypeChecker *checker,
                                                      const char *name);

unsigned char *type_checker_init_tracker_capture(TypeChecker *checker,
                                                        size_t *count);

void type_checker_init_tracker_restore(TypeChecker *checker,
                                              const unsigned char *snapshot,
                                              size_t count);

void type_checker_init_tracker_join(unsigned char *accumulator,
                                           const unsigned char *branch,
                                           size_t count);

int type_checker_statement_guarantees_termination(ASTNode *statement);

const char *type_checker_decl_link_name(const char *name, int is_extern,
                                               const char *link_name);

const char *type_checker_symbol_link_name(const Symbol *symbol);

int type_checker_link_name_matches_symbol(const Symbol *symbol,
                                                 const char *decl_name,
                                                 int decl_is_extern,
                                                 const char *decl_link_name);

void type_checker_note_gathered_parameter(FunctionDeclaration *declaration);

int type_checker_register_function_signature(TypeChecker *checker,
                                                    ASTNode *declaration);

Type *type_checker_method_receiver_struct_type(Type *receiver_type);

int type_checker_desugar_struct_method_call(TypeChecker *checker,
                                                   ASTNode *expression,
                                                   CallExpression *call);

Type *type_checker_default_integer_literal_type(TypeChecker *checker,
                                                     NumberLiteral *literal);

int type_checker_is_int64_min_magnitude(const ASTNode *operand);

Type *type_checker_infer_type_internal(TypeChecker *checker,
                                              ASTNode *expression);

const char *type_checker_tensor_option_identifier(ASTNode *node);
int type_checker_tensor_option_u32(TypeChecker *checker, ASTNode *node,
                                   const char *name, uint32_t maximum,
                                   uint32_t *out_value);
MtlcTensorElement type_checker_tensor_element_name(const char *name);
MtlcTensorLayout type_checker_tensor_layout_name(const char *name);
int type_checker_tensor_pointer_matches(Type *type,
                                        MtlcTensorElement element);
const char *type_checker_tile_layout_word(unsigned char layout);
Type *type_checker_row_vector_of(TypeChecker *checker, Type *element,
                                 size_t rows, const char *name);
Type *type_checker_tile_of(TypeChecker *checker, Type *element, size_t rows,
                           size_t columns, unsigned char layout);
int type_checker_in_kernel_body(TypeChecker *checker);
int type_checker_check_tile_type(TypeChecker *checker, Type *type,
                                 SourceLocation location);
int type_checker_check_tile_declaration(TypeChecker *checker,
                                        ASTNode *declaration,
                                        VarDeclaration *var_decl,
                                        Scope *scope, Type *type);
int type_checker_tile_assignable(TypeChecker *checker, Type *dest,
                                 Type *value, ASTNode *value_expr);
Type *type_checker_tile_binary(TypeChecker *checker, BinaryExpression *binop,
                               Type *left, Type *right,
                               SourceLocation location);
Type *type_checker_tile_unary(TypeChecker *checker, const char *op,
                              Type *operand, SourceLocation location);
Type *type_checker_tile_cast(TypeChecker *checker, ASTNode *expression,
                             Type *operand, Type *target);
Type *type_checker_tile_builtin(TypeChecker *checker, ASTNode *expression,
                                CallExpression *call, int *handled);
Type *type_checker_view_cast(TypeChecker *checker, ASTNode *expression,
                             ASTNode *operand, Type *pointer, Type *view);
int type_checker_tensor_view_matches(Type *type, MtlcTensorElement element);
int type_checker_tensor_c_is_zero_literal(const ASTNode *node);
int type_checker_refuse_tile_argument(TypeChecker *checker, ASTNode *argument,
                                      Type *type, const char *callee);
int type_checker_tile_mma_operands(TypeChecker *checker, ASTNode *expression,
                                   CallExpression *call,
                                   MtlcTensorMmaDesc *desc,
                                   Type **operand_types);
Type *type_checker_tensor_epilogue_builtin(TypeChecker *checker,
                                           ASTNode *expression,
                                           CallExpression *call,
                                           int *handled);

Type *type_checker_parse_function_pointer_type(TypeChecker *checker,
                                                      const char *name);

Type *type_checker_closure_env_sentinel(void);

Type *type_checker_build_tagged_enum_type(TypeChecker *checker,
                                                  const char *type_name,
                                                  EnumDeclaration *enum_decl);

typedef struct TypeCheckerLazyEnum {
  Type *te;
  EnumDeclaration decl;
} TypeCheckerLazyEnum;

void type_checker_drain_layouts(TypeChecker *checker);

void type_checker_lay_out_now(TypeChecker *checker, Type *type);

void type_checker_lazy_enums_destroy(TypeChecker *checker);

ASTNode *type_checker_placeholder_declaration(TypeChecker *checker,
                                              const Type *type);

int type_checker_settle_declaration(TypeChecker *checker, ASTNode *decl);

int type_checker_process_tagged_enum(TypeChecker *checker,
                                            ASTNode *enum_decl_node);

size_t type_checker_split_type_args(const char *text, char ***out);

Type *type_checker_instantiate_generic_enum(TypeChecker *checker,
                                                    const char *generic_name,
                                                    const char *type_arg_str);

int type_checker_report_generic_enum_owner(TypeChecker *checker,
                                           const ASTNode *object,
                                           const char *variant);

int type_checker_check_match_statement(TypeChecker *checker,
                                               ASTNode *statement);

typedef struct TypeCheckerValueFrame {
  int scope_id;
  ValueScopeKind kind;
  Type *target;
  Type *result;
  ASTNode *first_value;
  int saw_value;
  int saw_empty;
} TypeCheckerValueFrame;

Type *type_checker_check_value_scope(TypeChecker *checker, ASTNode *expression);
int type_checker_check_value_scope_statement(TypeChecker *checker,
                                             ASTNode *statement);
int type_checker_check_yield(TypeChecker *checker, ASTNode *statement);
int type_checker_flow_completes(TypeChecker *checker, const ASTNode *node);
ASTNode *type_checker_pick_constant_value(TypeChecker *checker,
                                          ASTNode *initializer);

int type_checker_check_if_statement(TypeChecker *checker,
                                           ASTNode *statement);

int type_checker_check_for_statement(TypeChecker *checker,
                                            ASTNode *statement);

int type_checker_check_switch_statement(TypeChecker *checker,
                                               ASTNode *statement);

Type *type_checker_check_aggregate_literal(TypeChecker *checker,
                                           ASTNode *expression, Type *target,
                                           int requires_constant);

#endif
