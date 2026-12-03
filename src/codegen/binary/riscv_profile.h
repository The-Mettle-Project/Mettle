#ifndef CODEGEN_BINARY_RISCV_PROFILE_H
#define CODEGEN_BINARY_RISCV_PROFILE_H

#include <stddef.h>
#include <stdint.h>

enum {
  RP_ROLE_TEST = 0,
  RP_ROLE_FOLDED,
  RP_ROLE_GUARD,
  RP_ROLE_LATCH,
  RP_ROLES,
  RP_FACTOR_CAP = 64
};

typedef struct {
  int64_t yes;
  int64_t no;
  int64_t role_yes[RP_ROLES];
  int64_t role_no[RP_ROLES];
} RpCount;

typedef struct {
  char *name;
  uint32_t hash;
  int64_t calls;
  int64_t cycles;
  RpCount *keys;
  int key_count;
  int bad;
} RpFunc;

void riscv_profile_set_map(const char *path);
void riscv_profile_set_use(const char *profile, const char *map);
const char *riscv_profile_map_path(void);
int riscv_profile_wanted(void);
const RpFunc *riscv_profile_function(const char *name);
long long riscv_profile_calls(const char *name);
void riscv_profile_reset_notes(void);
int riscv_profile_note(size_t fn, int call, int key, size_t item, int flip);

#endif
