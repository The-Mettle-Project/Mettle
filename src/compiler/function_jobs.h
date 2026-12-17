#ifndef FUNCTION_JOBS_H
#define FUNCTION_JOBS_H

#include <stddef.h>

#define METTLE_FUNCTION_JOB_TAG_SIZE 64

typedef void (*MettleFunctionJobRun)(void *context, size_t index);
typedef int (*MettleFunctionJobFinish)(void *context, size_t index, int keep);
typedef void (*MettleFunctionJobThread)(void *context);

typedef struct {
  size_t count;
  const size_t *sizes;
  MettleFunctionJobRun run;
  MettleFunctionJobFinish finish;
  MettleFunctionJobThread enter_thread;
  MettleFunctionJobThread leave_thread;
  void *context;
  int in_order;
} MettleFunctionJobs;

int mettle_function_jobs_run(const MettleFunctionJobs *jobs);
int mettle_function_jobs_ordered(const MettleFunctionJobs *jobs);
unsigned mettle_function_jobs_threads(void);
void mettle_function_jobs_allow_threads(int allowed);
void mettle_function_jobs_spill_output(void);
void mettle_function_jobs_lock(char *lock);
void mettle_function_jobs_unlock(char *lock);
void mettle_function_jobs_lock_parked(char *lock);
void mettle_function_jobs_checkpoint(void);
void mettle_function_jobs_exclusive_begin(void);
void mettle_function_jobs_exclusive_end(void);
size_t *mettle_function_jobs_order(size_t count, const size_t *sizes);
int mettle_function_jobs_in_order(void);
void mettle_function_job_enter(unsigned stage, size_t index);
void mettle_function_job_leave(void);
const char *mettle_function_job_tag(char *buffer);

#endif
