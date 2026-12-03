#include "ir_interp_lazy.h"
#include <stdlib.h>

#if defined(_WIN32) || defined(_WIN64)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#define II_LAZY_CHUNK ((size_t)64 * 1024)

typedef struct {
  unsigned char *base;
  size_t size;
} IILazyRange;

static IILazyRange *g_ranges;
static size_t g_range_count;
static size_t g_range_cap;
static volatile LONG g_range_lock;
static PVOID g_handler;

static void ii_lazy_lock(void) {
  while (InterlockedCompareExchange(&g_range_lock, 1, 0) != 0) {
    YieldProcessor();
  }
}

static void ii_lazy_unlock(void) { InterlockedExchange(&g_range_lock, 0); }

static LONG CALLBACK ii_lazy_fault(EXCEPTION_POINTERS *info) {
  const EXCEPTION_RECORD *record = info->ExceptionRecord;
  if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
      record->NumberParameters < 2) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  unsigned char *at = (unsigned char *)record->ExceptionInformation[1];
  unsigned char *chunk = NULL;
  size_t length = 0;
  ii_lazy_lock();
  for (size_t i = 0; i < g_range_count; i++) {
    const IILazyRange *r = &g_ranges[i];
    if (at >= r->base && at < r->base + r->size) {
      size_t offset = (size_t)(at - r->base) & ~(II_LAZY_CHUNK - 1u);
      chunk = r->base + offset;
      length = r->size - offset < II_LAZY_CHUNK ? r->size - offset
                                                 : II_LAZY_CHUNK;
      break;
    }
  }
  ii_lazy_unlock();
  if (!chunk || !VirtualAlloc(chunk, length, MEM_COMMIT, PAGE_READWRITE)) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  return EXCEPTION_CONTINUE_EXECUTION;
}

void *ir_interp_lazy_reserve(size_t size) {
  unsigned char *base =
      (unsigned char *)VirtualAlloc(NULL, size, MEM_RESERVE, PAGE_READWRITE);
  if (!base) {
    return NULL;
  }
  ii_lazy_lock();
  if (!g_handler) {
    g_handler = AddVectoredExceptionHandler(1, ii_lazy_fault);
  }
  if (g_range_count == g_range_cap) {
    size_t cap = g_range_cap ? g_range_cap * 2u : 16u;
    IILazyRange *grown =
        (IILazyRange *)realloc(g_ranges, cap * sizeof(IILazyRange));
    if (!grown) {
      ii_lazy_unlock();
      VirtualFree(base, 0, MEM_RELEASE);
      return NULL;
    }
    g_ranges = grown;
    g_range_cap = cap;
  }
  g_ranges[g_range_count].base = base;
  g_ranges[g_range_count].size = size;
  g_range_count++;
  ii_lazy_unlock();
  if (!g_handler) {
    ir_interp_lazy_release(base, size);
    return NULL;
  }
  return base;
}

void ir_interp_lazy_release(void *memory, size_t size) {
  (void)size;
  if (!memory) {
    return;
  }
  ii_lazy_lock();
  for (size_t i = 0; i < g_range_count; i++) {
    if (g_ranges[i].base == memory) {
      g_ranges[i] = g_ranges[--g_range_count];
      break;
    }
  }
  ii_lazy_unlock();
  VirtualFree(memory, 0, MEM_RELEASE);
}

#else

void *ir_interp_lazy_reserve(size_t size) { return calloc(size, 1); }

void ir_interp_lazy_release(void *memory, size_t size) {
  (void)size;
  free(memory);
}

#endif
