#ifndef CODEGEN_BINARY_DEFERRED_H
#define CODEGEN_BINARY_DEFERRED_H

#include <stddef.h>
#include <stdint.h>

struct CodeGenerator;

typedef enum {
  BINARY_DEFERRED_EXTERNAL,
  BINARY_DEFERRED_CSTRING,
  BINARY_DEFERRED_STRING_VALUE,
  BINARY_DEFERRED_FUNCTION_MAPPING,
  BINARY_DEFERRED_LOCATION_MAPPING,
  BINARY_DEFERRED_TRAP_SITE
} BinaryDeferredKind;

typedef struct {
  BinaryDeferredKind kind;
  char *name;
  char *second_name;
  char *bytes;
  size_t byte_count;
  char *function_name;
  char *filename;
  char *message;
  char *detail;
  size_t line;
  size_t column;
  uint32_t trap_kind;
} BinaryDeferredItem;

typedef struct BinaryDeferred {
  BinaryDeferredItem *items;
  size_t count;
  size_t capacity;
} BinaryDeferred;

#define BINARY_JOB_LABEL_MARK '\001'
#define BINARY_JOB_LABEL_SIZE 96

BinaryDeferredItem *binary_deferred_add(BinaryDeferred *deferred,
                                        BinaryDeferredKind kind);
int binary_deferred_set(char **slot, const char *text);
int binary_deferred_set_bytes(BinaryDeferredItem *item, const char *bytes,
                              size_t byte_count);
void binary_deferred_destroy(BinaryDeferred *deferred);
const char *binary_job_label_resolve(const char *name, int base, char *buffer,
                                     size_t buffer_size);

#endif
