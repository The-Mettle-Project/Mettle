#include "codegen/binary/riscv_ir_internal.h"

#include <stdlib.h>
#include <string.h>

static size_t rv_hash(const char *key) {
  size_t h = 1469598103u;
  while (*key) {
    h = (h ^ (unsigned char)*key++) * 16777619u;
  }
  return h;
}

static size_t rv_slot_of(const RvMap *map, const char *key) {
  size_t mask = map->capacity - 1;
  size_t i = rv_hash(key) & mask;
  while (map->keys[i] && strcmp(map->keys[i], key) != 0) {
    i = (i + 1) & mask;
  }
  return i;
}

int rv_map_init(RvMap *map, size_t expected) {
  size_t capacity = 16;
  while (capacity < expected * 2 + 2) {
    capacity *= 2;
  }
  map->keys = calloc(capacity, sizeof(*map->keys));
  map->values = calloc(capacity, sizeof(*map->values));
  map->capacity = capacity;
  map->count = 0;
  if (!map->keys || !map->values) {
    rv_map_free(map);
    return 0;
  }
  return 1;
}

void rv_map_free(RvMap *map) {
  free(map->keys);
  free(map->values);
  map->keys = NULL;
  map->values = NULL;
  map->capacity = 0;
  map->count = 0;
}

int rv_map_get(const RvMap *map, const char *key, int *value) {
  size_t i;
  if (!key || !map->capacity) {
    return 0;
  }
  i = rv_slot_of(map, key);
  if (!map->keys[i]) {
    return 0;
  }
  if (value) {
    *value = map->values[i];
  }
  return 1;
}

static int rv_map_grow(RvMap *map) {
  RvMap bigger;
  size_t i;
  if (!rv_map_init(&bigger, map->capacity)) {
    return 0;
  }
  for (i = 0; i < map->capacity; i++) {
    if (map->keys[i]) {
      size_t at = rv_slot_of(&bigger, map->keys[i]);
      bigger.keys[at] = map->keys[i];
      bigger.values[at] = map->values[i];
      bigger.count++;
    }
  }
  rv_map_free(map);
  *map = bigger;
  return 1;
}

int rv_map_put(RvMap *map, const char *key, int value) {
  size_t i;
  if (!key) {
    return 0;
  }
  if ((map->count + 1) * 10 > map->capacity * 7 && !rv_map_grow(map)) {
    return 0;
  }
  i = rv_slot_of(map, key);
  if (!map->keys[i]) {
    map->keys[i] = key;
    map->count++;
  }
  map->values[i] = value;
  return 1;
}
