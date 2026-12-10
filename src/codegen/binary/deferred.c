#include "codegen/binary/deferred.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

BinaryDeferredItem *binary_deferred_add(BinaryDeferred *deferred,
                                        BinaryDeferredKind kind) {
  BinaryDeferredItem *item = NULL;

  if (!deferred) {
    return NULL;
  }
  if (deferred->count == deferred->capacity) {
    size_t capacity = deferred->capacity ? deferred->capacity * 2u : 8u;
    BinaryDeferredItem *grown =
        realloc(deferred->items, capacity * sizeof(BinaryDeferredItem));
    if (!grown) {
      return NULL;
    }
    deferred->items = grown;
    deferred->capacity = capacity;
  }
  item = &deferred->items[deferred->count++];
  memset(item, 0, sizeof(*item));
  item->kind = kind;
  return item;
}

int binary_deferred_set(char **slot, const char *text) {
  size_t length = 0;

  if (!slot) {
    return 0;
  }
  *slot = NULL;
  if (!text) {
    return 1;
  }
  length = strlen(text);
  *slot = malloc(length + 1u);
  if (!*slot) {
    return 0;
  }
  memcpy(*slot, text, length + 1u);
  return 1;
}

int binary_deferred_set_bytes(BinaryDeferredItem *item, const char *bytes,
                              size_t byte_count) {
  if (!item || !bytes) {
    return 0;
  }
  item->bytes = malloc(byte_count + 1u);
  if (!item->bytes) {
    return 0;
  }
  memcpy(item->bytes, bytes, byte_count);
  item->bytes[byte_count] = '\0';
  item->byte_count = byte_count;
  return 1;
}

void binary_deferred_destroy(BinaryDeferred *deferred) {
  if (!deferred) {
    return;
  }
  for (size_t i = 0; i < deferred->count; i++) {
    BinaryDeferredItem *item = &deferred->items[i];
    free(item->name);
    free(item->second_name);
    free(item->bytes);
    free(item->function_name);
    free(item->filename);
    free(item->message);
    free(item->detail);
  }
  free(deferred->items);
  deferred->items = NULL;
  deferred->count = 0;
  deferred->capacity = 0;
}

const char *binary_job_label_resolve(const char *name, int base, char *buffer,
                                     size_t buffer_size) {
  const char *split = NULL;
  int written = 0;

  if (!name || name[0] != BINARY_JOB_LABEL_MARK) {
    return name;
  }
  split = strchr(name + 1, BINARY_JOB_LABEL_MARK);
  if (!split || !buffer) {
    return name;
  }
  written = snprintf(buffer, buffer_size, "%.*s%d", (int)(split - name - 1),
                     name + 1, base + atoi(split + 1));
  if (written < 0 || (size_t)written >= buffer_size) {
    return name;
  }
  return buffer;
}
