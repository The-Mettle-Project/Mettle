#include "function_jobs.h"

#include "../common.h"
#include "compiler_context.h"
#include "compiler_crash.h"
#include "compiler_stack.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JOB_THREADS_MAX 32u
#define JOB_THREADS_DEFAULT_MAX 8u
#define JOB_THREADS_MIN_WORK 4096u

typedef enum { JOB_ORDER_FORWARD, JOB_ORDER_REVERSE, JOB_ORDER_SIZE, JOB_ORDER_SHUFFLE } JobOrder;

typedef struct {
  size_t size;
  size_t index;
} JobSize;

typedef struct {
  char *data;
  size_t size;
  size_t capacity;
} JobCapture;

typedef struct {
  const MettleFunctionJobs *jobs;
  const size_t *order;
  JobCapture *captures;
  MettleCompilerContext *contexts;
  MettleCompilerContext ambient;
  size_t next;
  int threaded;
} JobRun;

static MTLC_THREAD_LOCAL int g_job_active;
static MTLC_THREAD_LOCAL unsigned g_job_stage;
static MTLC_THREAD_LOCAL size_t g_job_index;
static MTLC_THREAD_LOCAL unsigned long long g_job_serial;
static unsigned long long g_loose_serial;

static unsigned g_job_running;
static char g_job_pause;
static char g_job_exclusive_lock;
static MTLC_THREAD_LOCAL int g_job_counted;
static MTLC_THREAD_LOCAL int g_job_exclusive_held;
static MTLC_THREAD_LOCAL unsigned g_job_exclusive_depth;
static int g_job_threads_allowed;

#if defined(_WIN32) || defined(_WIN64)
static void mtlc_host_capture_begin(JobCapture *capture) {
  (void)capture;
}

static void mtlc_host_capture_end(void) {
}

static void mtlc_host_capture_replay(JobCapture *capture) {
  (void)capture;
}

static void mtlc_host_capture_spill(void) {
}
#else
void mtlc_host_capture_begin(JobCapture *capture);
void mtlc_host_capture_end(void);
void mtlc_host_capture_replay(JobCapture *capture);
void mtlc_host_capture_spill(void);
long long mtlc_host_thread_create(
    void *attributes,
    unsigned long long stack,
    unsigned (*start)(void *),
    void *argument,
    unsigned flags,
    unsigned *thread_id
);
unsigned mtlc_host_thread_wait(long long handle, unsigned milliseconds);
int mtlc_host_thread_close(long long handle);
unsigned mtlc_host_thread_hardware_count(void);
void mettle_thread_sleep_ms(unsigned milliseconds);
#endif

static JobOrder job_order_from_environment(unsigned long long *seed) {
  const char *text = getenv("METTLE_JOB_ORDER");
  *seed = 1u;
  if (!text || !*text || strcmp(text, "forward") == 0) {
    return JOB_ORDER_FORWARD;
  }

  if (strcmp(text, "reverse") == 0) {
    return JOB_ORDER_REVERSE;
  }

  if (strcmp(text, "size") == 0) {
    return JOB_ORDER_SIZE;
  }

  if (strncmp(text, "shuffle", 7) == 0) {
    if (text[7] == ':') {
      *seed = strtoull(text + 8, NULL, 10);
    }

    return JOB_ORDER_SHUFFLE;
  }

  return JOB_ORDER_FORWARD;
}

static unsigned long long job_order_next(unsigned long long *state) {
  unsigned long long value = *state;
  value ^= value << 13;
  value ^= value >> 7;
  value ^= value << 17;
  *state = value;
  return value;
}

static void job_order_shuffle(size_t *order, size_t count, unsigned long long seed) {
  unsigned long long state = seed * 0x9e3779b97f4a7c15ull + 0x2545f4914f6cdd1dull;
  if (!state) {
    state = 1u;
  }

  for (size_t remaining = count; remaining > 1u; remaining--) {
    size_t chosen = (size_t)(job_order_next(&state) % remaining);
    size_t held = order[remaining - 1u];
    order[remaining - 1u] = order[chosen];
    order[chosen] = held;
  }
}

static int job_size_compare(const void *left, const void *right) {
  const JobSize *first = left;
  const JobSize *second = right;
  if (first->size != second->size) {
    return first->size > second->size ? -1 : 1;
  }

  if (first->index != second->index) {
    return first->index < second->index ? -1 : 1;
  }

  return 0;
}

static void job_order_by_size(size_t *order, size_t count, const size_t *sizes) {
  JobSize *pairs = malloc((count + 1u) * sizeof(JobSize));
  if (!pairs) {
    return;
  }

  for (size_t index = 0; index < count; index++) {
    pairs[index].size = sizes[index];
    pairs[index].index = index;
  }

  qsort(pairs, count, sizeof(JobSize), job_size_compare);
  for (size_t index = 0; index < count; index++) {
    order[index] = pairs[index].index;
  }

  free(pairs);
}

int mettle_function_jobs_in_order(void) {
  unsigned long long seed;
  return job_order_from_environment(&seed) == JOB_ORDER_FORWARD;
}

static size_t *job_order_make(size_t count, const size_t *sizes, int largest_first) {
  unsigned long long seed;
  JobOrder kind = job_order_from_environment(&seed);
  size_t *order = malloc((count + 1u) * sizeof(size_t));
  if (!order) {
    return NULL;
  }

  if (kind == JOB_ORDER_FORWARD && largest_first) {
    kind = JOB_ORDER_SIZE;
  }

  for (size_t position = 0; position < count; position++) {
    order[position] = kind == JOB_ORDER_REVERSE ? count - 1u - position : position;
  }

  if (kind == JOB_ORDER_SIZE && sizes) {
    job_order_by_size(order, count, sizes);
  }

  if (kind == JOB_ORDER_SHUFFLE) {
    job_order_shuffle(order, count, seed);
  }

  return order;
}

size_t *mettle_function_jobs_order(size_t count, const size_t *sizes) {
  return job_order_make(count, sizes, 0);
}

void mettle_function_job_enter(unsigned stage, size_t index) {
  g_job_active = 1;
  g_job_stage = stage;
  g_job_index = index;
  g_job_serial = 0;
}

void mettle_function_job_leave(void) {
  g_job_active = 0;
}

const char *mettle_function_job_tag(char *buffer) {
  if (g_job_active) {
    snprintf(
        buffer,
        METTLE_FUNCTION_JOB_TAG_SIZE,
        "%u_%zu_%llu",
        g_job_stage,
        g_job_index,
        g_job_serial++
    );
  } else {
    unsigned long long serial = __atomic_fetch_add(&g_loose_serial, 1u, __ATOMIC_RELAXED);
    snprintf(buffer, METTLE_FUNCTION_JOB_TAG_SIZE, "0_0_%llu", serial);
  }

  return buffer;
}

static void job_thread_yield(void) {
#if !defined(_WIN32) && !defined(_WIN64)
  mettle_thread_sleep_ms(0u);
#endif
}

void mettle_function_jobs_spill_output(void) {
  mtlc_host_capture_spill();
}

void mettle_function_jobs_lock(char *lock) {
  unsigned spins = 0;
  while (__atomic_test_and_set(lock, __ATOMIC_ACQUIRE)) {
    if (++spins > 256u) {
      job_thread_yield();
      spins = 0;
    }
  }
}

void mettle_function_jobs_unlock(char *lock) {
  __atomic_clear(lock, __ATOMIC_RELEASE);
}

static void job_activate(void) {
  for (;;) {
    while (__atomic_load_n(&g_job_pause, __ATOMIC_SEQ_CST)) {
      job_thread_yield();
    }

    __atomic_fetch_add(&g_job_running, 1u, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&g_job_pause, __ATOMIC_SEQ_CST)) {
      g_job_counted = 1;
      return;
    }

    __atomic_fetch_sub(&g_job_running, 1u, __ATOMIC_SEQ_CST);
  }
}

static void job_deactivate(void) {
  g_job_counted = 0;
  __atomic_fetch_sub(&g_job_running, 1u, __ATOMIC_SEQ_CST);
}

void mettle_function_jobs_lock_parked(char *lock) {
  if (!g_job_counted || g_job_exclusive_held) {
    mettle_function_jobs_lock(lock);
    return;
  }

  job_deactivate();
  mettle_function_jobs_lock(lock);
  job_activate();
}

void mettle_function_jobs_checkpoint(void) {
  if (g_job_counted && !g_job_exclusive_held && __atomic_load_n(&g_job_pause, __ATOMIC_SEQ_CST)) {
    job_deactivate();
    job_activate();
  }
}

void mettle_function_jobs_exclusive_begin(void) {
  if (g_job_exclusive_depth++ > 0 || !g_job_counted) {
    return;
  }

  job_deactivate();
  mettle_function_jobs_lock(&g_job_exclusive_lock);
  __atomic_store_n(&g_job_pause, 1, __ATOMIC_SEQ_CST);
  while (__atomic_load_n(&g_job_running, __ATOMIC_SEQ_CST) != 0u) {
    job_thread_yield();
  }

  g_job_exclusive_held = 1;
}

void mettle_function_jobs_exclusive_end(void) {
  if (--g_job_exclusive_depth > 0 || !g_job_exclusive_held) {
    return;
  }

  g_job_exclusive_held = 0;
  __atomic_store_n(&g_job_pause, 0, __ATOMIC_SEQ_CST);
  mettle_function_jobs_unlock(&g_job_exclusive_lock);
  job_activate();
}

#if !defined(_WIN32) && !defined(_WIN64)
static unsigned job_threads_busy(void) {
  char text[64];
  unsigned busy = 0;
  FILE *file = fopen("/proc/loadavg", "r");
  if (!file) {
    return 0;
  }

  if (fgets(text, sizeof(text), file)) {
    double load = strtod(text, NULL);
    busy = load > 0.0 ? (unsigned)(load + 0.5) : 0u;
  }

  fclose(file);
  return busy;
}

static unsigned job_threads_default(unsigned hardware) {
  static unsigned cached;
  unsigned count = __atomic_load_n(&cached, __ATOMIC_RELAXED);
  unsigned busy = 0;

  if (count) {
    return count;
  }

  count = hardware / 2u;
  if (count > JOB_THREADS_DEFAULT_MAX) {
    count = JOB_THREADS_DEFAULT_MAX;
  }

  busy = job_threads_busy();
  if (busy >= hardware) {
    count = 1u;
  } else if (count > hardware - busy) {
    count = hardware - busy;
  }

  if (count < 1u) {
    count = 1u;
  }

  __atomic_store_n(&cached, count, __ATOMIC_RELAXED);
  return count;
}
#endif

void mettle_function_jobs_allow_threads(int allowed) {
  g_job_threads_allowed = allowed;
}

unsigned mettle_function_jobs_threads(void) {
#if defined(_WIN32) || defined(_WIN64)
  return 1u;
#else
  const char *text = getenv("METTLE_JOBS");
  unsigned hardware = 0;
  unsigned count = 1u;
  if (!g_job_threads_allowed) {
    return 1u;
  }

  hardware = mtlc_host_thread_hardware_count();
  if (text && *text) {
    long wanted = strtol(text, NULL, 10);
    count = wanted > 0 ? (unsigned)wanted : hardware;
  } else {
    count = job_threads_default(hardware);
  }

  if (count < 1u) {
    count = 1u;
  }

  return count > JOB_THREADS_MAX ? JOB_THREADS_MAX : count;
#endif
}

static void job_run_one(JobRun *run, size_t index) {
  if (run->threaded) {
    job_activate();
  }

  mtlc_host_capture_begin(&run->captures[index]);
  run->jobs->run(run->jobs->context, index);
  mtlc_host_capture_end();
  run->contexts[index] = *mettle_compiler_ctx();
  if (run->threaded) {
    job_deactivate();
  }
}

static int job_finish_one(JobRun *run, size_t index, int keep) {
  if (keep) {
    *mettle_compiler_ctx() = run->contexts[index];
    mtlc_host_capture_replay(&run->captures[index]);
  } else {
    free(run->captures[index].data);
    run->captures[index].data = NULL;
  }

  return run->jobs->finish(run->jobs->context, index, keep);
}

static void job_run_claimed(JobRun *run) {
  size_t count = run->jobs->count;
  for (;;) {
    size_t position = __atomic_fetch_add(&run->next, 1u, __ATOMIC_ACQ_REL);
    if (position >= count) {
      return;
    }

    job_run_one(run, run->order[position]);
  }
}

#if !defined(_WIN32) && !defined(_WIN64)
static unsigned job_thread_entry(void *argument) {
  JobRun *run = argument;
  *mettle_compiler_ctx() = run->ambient;
  if (run->jobs->enter_thread) {
    run->jobs->enter_thread(run->jobs->context);
  }

  job_run_claimed(run);
  if (run->jobs->leave_thread) {
    run->jobs->leave_thread(run->jobs->context);
  }

  mettle_compiler_ctx_release();
  return 0;
}
#endif

static void job_run_threads(JobRun *run, unsigned threads) {
#if defined(_WIN32) || defined(_WIN64)
  (void)threads;
  job_run_claimed(run);
#else
  long long handles[JOB_THREADS_MAX];
  unsigned started = 0;
  size_t stack = mettle_compiler_stack_bytes();

  run->ambient = *mettle_compiler_ctx();
  run->threaded = 1;
  fflush(stdout);
  fflush(stderr);
  for (unsigned index = 0; index + 1u < threads; index++) {
    unsigned thread_id = 0;
    long long handle = mtlc_host_thread_create(NULL, stack, job_thread_entry, run, 0, &thread_id);
    if (!handle) {
      break;
    }

    handles[started++] = handle;
  }

  job_run_claimed(run);
  for (unsigned index = 0; index < started; index++) {
    mtlc_host_thread_wait(handles[index], 0xffffffffu);
    mtlc_host_thread_close(handles[index]);
  }

  run->threaded = 0;
  *mettle_compiler_ctx() = run->ambient;
#endif
}

static size_t job_threads_min_work(void) {
  const char *text = getenv("METTLE_JOBS_MIN_WORK");
  if (text && *text) {
    return (size_t)strtoull(text, NULL, 10);
  }

  return JOB_THREADS_MIN_WORK;
}

static unsigned job_threads_for(const MettleFunctionJobs *jobs) {
  unsigned threads = mettle_function_jobs_threads();
  size_t work = 0;

  if (jobs->in_order || jobs->count < 2u || threads < 2u) {
    return 1u;
  }

  for (size_t index = 0; index < jobs->count; index++) {
    work += jobs->sizes ? jobs->sizes[index] : 1u;
  }

  if (work < job_threads_min_work()) {
    return 1u;
  }

  return threads > jobs->count ? (unsigned)jobs->count : threads;
}

static int job_run_serial_in_order(JobRun *run) {
  for (size_t index = 0; index < run->jobs->count; index++) {
    job_run_one(run, index);
    if (!job_finish_one(run, index, 1)) {
      return 0;
    }
  }

  return 1;
}

static int job_finish_all(JobRun *run) {
  int keep = 1;
  for (size_t index = 0; index < run->jobs->count; index++) {
    if (!job_finish_one(run, index, keep)) {
      keep = 0;
    }
  }

  return keep;
}

int mettle_function_jobs_ordered(const MettleFunctionJobs *jobs) {
  return job_threads_for(jobs) < 2u && (jobs->in_order || mettle_function_jobs_in_order());
}

int mettle_function_jobs_run(const MettleFunctionJobs *jobs) {
  JobRun run;
  unsigned threads = job_threads_for(jobs);
  size_t *order = NULL;
  int ok = 0;

  mettle_compiler_ice_set_output_hook(mettle_function_jobs_spill_output);
  memset(&run, 0, sizeof(run));
  run.jobs = jobs;
  run.captures = calloc(jobs->count + 1u, sizeof(JobCapture));
  run.contexts = calloc(jobs->count + 1u, sizeof(MettleCompilerContext));
  if (!run.captures || !run.contexts) {
    free(run.captures);
    free(run.contexts);
    return 0;
  }

  if (mettle_function_jobs_ordered(jobs)) {
    ok = job_run_serial_in_order(&run);
    free(run.captures);
    free(run.contexts);
    return ok;
  }

  order = job_order_make(jobs->count, jobs->sizes, threads > 1u);
  if (!order) {
    free(run.captures);
    free(run.contexts);
    return 0;
  }

  run.ambient = *mettle_compiler_ctx();
  run.order = order;
  if (threads > 1u) {
    job_run_threads(&run, threads);
  } else {
    job_run_claimed(&run);
  }

  ok = job_finish_all(&run);
  if (ok) {
    *mettle_compiler_ctx() = run.ambient;
  }

  free(order);
  free(run.captures);
  free(run.contexts);
  return ok;
}
