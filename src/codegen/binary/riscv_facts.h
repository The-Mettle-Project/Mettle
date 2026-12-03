#ifndef CODEGEN_BINARY_RISCV_FACTS_H
#define CODEGEN_BINARY_RISCV_FACTS_H

#include <stddef.h>

typedef enum {
  RV_FACT_LOWER = 0,
  RV_FACT_WEIGHTS,
  RV_FACT_SHAPE,
  RV_FACT_FIELD,
  RV_FACT_FINAL,
  RV_FACT_ROUTINE_EXPECTED,
  RV_FACT_ROUTINE,
  RV_FACT_CANDIDATE,
  RV_FACT_INLINE,
  RV_FACT_INLINE_JOINT,
  RV_FACT_INLINE_PROFILE,
  RV_FACT_UPPER,
  RV_FACT_PAIRS,
  RV_FACT_CHECKS_KEPT,
  RV_FACT_CHECKS,
  RV_FACT_SAVES,
  RV_FACT_FOLD,
  RV_FACT_OUTLINE,
  RV_FACT_FREE,
  RV_FACT_FREE_NAMED,
  RV_FACT_PROFILE,
  RV_FACT_STACK,
  RV_FACT_CODE,
  RV_FACT_TRADE,
  RV_FACT_DID,
  RV_FACT_DECLINED,
  RV_FACT_LOOP,
  RV_FACT_SAVE_TRADE,
  RV_FACT_KIND_COUNT
} RvFactKind;

#define RV_FACT_VALUES 24

typedef struct {
  RvFactKind kind;
  char *fn;
  char *text;
  char *line;
  long long v[RV_FACT_VALUES];
  int count;
  int group;
} RvFact;

void rv_facts_keep(int on);
int rv_facts_kept(void);
void rv_facts_mute(int on);
int rv_facts_muted(void);
int rv_fact_wanted(int report);
void rv_fact(int report, RvFactKind kind, const char *fn, const char *text,
             const long long *values, int count, const char *format, ...);
size_t rv_fact_count(void);
const RvFact *rv_fact_at(size_t i);
const RvFact *rv_fact_find(RvFactKind kind, const char *fn);
void rv_facts_clear(void);
void rv_facts_scope(const char *fn, int group);
void rv_facts_drop(const char *fn);
int rv_fact_group_live(const RvFact *f, int winner);
const char *rm_order_name(int k);

#endif
