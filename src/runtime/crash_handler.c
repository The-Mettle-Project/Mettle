#include "crash_handler.h"
#include "owned.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#ifndef STATUS_HEAP_CORRUPTION
#define STATUS_HEAP_CORRUPTION ((DWORD)0xC0000374)
#endif
#ifndef STATUS_STACK_BUFFER_OVERRUN
#define STATUS_STACK_BUFFER_OVERRUN ((DWORD)0xC0000409)
#endif
#else
#include <signal.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <pthread.h>
#include <sys/ucontext.h>
#elif defined(__linux__)
#include <ucontext.h>
#endif
#endif

static const MettleCrashDebugHeader *g_runtime_debug_header = NULL;
static const MettleCrashFunctionInfo *g_runtime_debug_functions = NULL;
static size_t g_runtime_debug_function_count = 0;
static const MettleCrashLocationInfo *g_runtime_debug_locations = NULL;
static size_t g_runtime_debug_location_count = 0;
static const MettleCrashTrapSiteInfo *g_runtime_debug_trap_sites = NULL;
static size_t g_runtime_debug_trap_site_count = 0;

static MettleCrashLocationInfo *g_runtime_sorted_locations = NULL;
static size_t g_runtime_sorted_location_count = 0;

#define METTLE_CRASH_EXTRA_CODE_LIMIT 4096u

typedef struct {
  const MettleCrashFunctionInfo *functions;
  size_t function_count;
  const MettleCrashLocationInfo *locations;
  size_t location_count;
} MettleCrashExtraCode;

static MettleCrashExtraCode g_runtime_extra_code[METTLE_CRASH_EXTRA_CODE_LIMIT];
static volatile size_t g_runtime_extra_code_count = 0;

#if defined(_WIN32) || defined(_WIN64)
static volatile LONG g_runtime_debug_handler_installed = 0;
static PVOID g_runtime_debug_vectored_handler = NULL;
static uintptr_t g_runtime_image_start = 0;
static uintptr_t g_runtime_image_end = 0;
#else
static volatile sig_atomic_t g_runtime_debug_handler_installed = 0;
#endif

static volatile uintptr_t g_runtime_debug_owner = 0;

static uintptr_t mettle_crash_thread_id(void) {
#if defined(_WIN32) || defined(_WIN64)
  return (uintptr_t)GetCurrentThreadId();
#elif defined(__linux__) && defined(__x86_64__)
  long id;
  __asm__ volatile("syscall" : "=a"(id) : "a"(186L) : "rcx", "r11", "memory");
  return (uintptr_t)id;
#elif defined(__linux__) && defined(__aarch64__)
  register long number __asm__("x8") = 178;
  register long id __asm__("x0");
  __asm__ volatile("svc 0" : "=r"(id) : "r"(number) : "memory");
  return (uintptr_t)id;
#else
  return (uintptr_t)pthread_self();
#endif
}

static int mettle_crash_handler_enter(void) {
  uintptr_t self = mettle_crash_thread_id();
  if (__atomic_load_n(&g_runtime_debug_owner, __ATOMIC_ACQUIRE) == self) {
    return 0;
  }
  for (;;) {
    uintptr_t expected = 0;
    if (__atomic_compare_exchange_n(&g_runtime_debug_owner, &expected, self, 0,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      (void)fflush(NULL);
      return 1;
    }
  }
}

static void mettle_crash_handler_leave(void) {
  __atomic_store_n(&g_runtime_debug_owner, 0, __ATOMIC_RELEASE);
}

static void mettle_crash_write_decimal_uintptr(uintptr_t value) {
  char buffer[32];
  size_t index = sizeof(buffer);
  buffer[--index] = '\0';

  do {
    buffer[--index] = (char)('0' + (value % 10u));
    value /= 10u;
  } while (value != 0 && index > 0);

  mettle_crash_write_stderr(buffer + index);
}

static void mettle_crash_write_decimal_uint64(uint64_t value) {
  char buffer[32];
  size_t index = sizeof(buffer);
  buffer[--index] = '\0';

  do {
    buffer[--index] = (char)('0' + (value % 10u));
    value /= 10u;
  } while (value != 0 && index > 0);

  mettle_crash_write_stderr(buffer + index);
}

static void mettle_crash_write_hex_uintptr(uintptr_t value, size_t width) {
  static const char digits[] = "0123456789ABCDEF";
  char buffer[2 + (sizeof(uintptr_t) * 2) + 1];
  size_t index = sizeof(buffer);
  buffer[--index] = '\0';

  size_t digit_count = 0;
  do {
    buffer[--index] = digits[value & 0xFu];
    value >>= 4u;
    digit_count++;
  } while ((value != 0 || digit_count < width) && index > 2);

  buffer[--index] = 'x';
  buffer[--index] = '0';
  mettle_crash_write_stderr(buffer + index);
}

static void mettle_crash_write_pointer(const void *value) {
  mettle_crash_write_hex_uintptr((uintptr_t)value, sizeof(uintptr_t) * 2);
}

static void mettle_crash_write_newline(void);

extern long long (*mettle_crash_heap_classifier)(void *address);

static void mettle_crash_classify_fault_address(uintptr_t fault_address,
                                                uintptr_t stack_low,
                                                uintptr_t stack_high) {
  if (fault_address == 0) {
    return;
  }
  if (fault_address < 4096) {
    mettle_crash_write_stderr("This address is null plus offset ");
    mettle_crash_write_decimal_uintptr(fault_address);
    mettle_crash_write_stderr(
        ": a field or array access through a null pointer");
    mettle_crash_write_newline();
    return;
  }
  if (mettle_crash_heap_classifier) {
    long long freed_size = mettle_crash_heap_classifier((void *)fault_address);
    if (freed_size > 0) {
      mettle_crash_write_stderr("This address is inside a ");
      mettle_crash_write_decimal_uintptr((uintptr_t)freed_size);
      mettle_crash_write_stderr(
          "-byte heap block that was already freed: use-after-free");
      mettle_crash_write_newline();
      return;
    }
  }
  if (stack_low != 0 && stack_high > stack_low &&
      fault_address >= stack_low - 0x100000 && fault_address < stack_high) {
    mettle_crash_write_stderr(
        "This address is in this thread's stack region: likely a dangling "
        "pointer to a stack frame that no longer exists, or a stack array "
        "overrun");
    mettle_crash_write_newline();
  }
}

static void mettle_crash_write_newline(void) {
#if defined(_WIN32) || defined(_WIN64)
  mettle_crash_write_stderr("\r\n");
#else
  mettle_crash_write_stderr("\n");
#endif
}

#if defined(_WIN32) || defined(_WIN64)
const char *mettle_crash_exception_name(DWORD code) {
  switch (code) {
  case EXCEPTION_ACCESS_VIOLATION:
    return "access violation";
  case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    return "array bounds exceeded";
  case EXCEPTION_BREAKPOINT:
    return "breakpoint";
  case EXCEPTION_DATATYPE_MISALIGNMENT:
    return "datatype misalignment";
  case EXCEPTION_FLT_DIVIDE_BY_ZERO:
    return "floating-point divide by zero";
  case EXCEPTION_ILLEGAL_INSTRUCTION:
    return "illegal instruction";
  case EXCEPTION_IN_PAGE_ERROR:
    return "in-page error";
  case EXCEPTION_INT_DIVIDE_BY_ZERO:
    return "integer divide by zero";
  case EXCEPTION_INT_OVERFLOW:
    return "integer overflow";
  case EXCEPTION_STACK_OVERFLOW:
    return "stack overflow";
  case STATUS_HEAP_CORRUPTION:
    return "heap corruption";
  case STATUS_STACK_BUFFER_OVERRUN:
    return "stack buffer overrun";
  default:
    return "unknown exception";
  }
}
#else
static const char *mettle_crash_signal_name(int signo) {
  switch (signo) {
  case SIGSEGV:
    return "segmentation fault (invalid memory access)";
  case SIGBUS:
    return "bus error (misaligned or invalid memory access)";
  case SIGFPE:
    return "arithmetic exception (e.g. integer divide by zero)";
  case SIGILL:
    return "illegal instruction";
  case SIGABRT:
    return "aborted";
  case SIGTRAP:
    return "trace or breakpoint trap";
  default:
    return "fatal signal";
  }
}
#endif

static int mettle_crash_address_is_readable(const void *address,
                                            size_t length) {
  if (!address || length == 0) {
    return 0;
  }

#if defined(_WIN32) || defined(_WIN64)
  MEMORY_BASIC_INFORMATION info;
  if (VirtualQuery(address, &info, sizeof(info)) == 0) {
    return 0;
  }
  if (info.State != MEM_COMMIT) {
    return 0;
  }
  if ((info.Protect & PAGE_GUARD) != 0 || info.Protect == PAGE_NOACCESS) {
    return 0;
  }

  uintptr_t start = (uintptr_t)address;
  uintptr_t region_start = (uintptr_t)info.BaseAddress;
  uintptr_t region_end = region_start + info.RegionSize;
  return start >= region_start && start + length <= region_end;
#else
  return mettle_address_is_readable(address, (unsigned long long)length);
#endif
}

static const MettleCrashLocationInfo *g_runtime_sort_base = NULL;

static int mettle_crash_compare_location_index(const void *left,
                                               const void *right) {
  size_t index_left = *(const size_t *)left;
  size_t index_right = *(const size_t *)right;
  uintptr_t addr_left = (uintptr_t)g_runtime_sort_base[index_left].address;
  uintptr_t addr_right = (uintptr_t)g_runtime_sort_base[index_right].address;
  if (addr_left < addr_right) {
    return -1;
  }
  if (addr_left > addr_right) {
    return 1;
  }
  if (index_left < index_right) {
    return -1;
  }
  if (index_left > index_right) {
    return 1;
  }
  return 0;
}

static void mettle_crash_release_sorted_locations(void) {
  free(g_runtime_sorted_locations);
  g_runtime_sorted_locations = NULL;
  g_runtime_sorted_location_count = 0;
}

static int mettle_crash_prepare_sorted_locations(
    const MettleCrashLocationInfo *locations, size_t location_count) {
  mettle_crash_release_sorted_locations();
  if (!locations || location_count == 0) {
    return 1;
  }

  size_t *order = (size_t *)malloc(location_count * sizeof(size_t));
  if (!order) {
    return 0;
  }
  g_runtime_sorted_locations =
      (MettleCrashLocationInfo *)malloc(location_count *
                                      sizeof(MettleCrashLocationInfo));
  if (!g_runtime_sorted_locations) {
    free(order);
    return 0;
  }
  for (size_t i = 0; i < location_count; i++) {
    order[i] = i;
  }
  g_runtime_sort_base = locations;
  qsort(order, location_count, sizeof(size_t),
        mettle_crash_compare_location_index);
  g_runtime_sort_base = NULL;
  for (size_t i = 0; i < location_count; i++) {
    g_runtime_sorted_locations[i] = locations[order[i]];
  }
  free(order);
  g_runtime_sorted_location_count = location_count;
  return 1;
}

static const MettleCrashFunctionInfo *
mettle_crash_find_function(uintptr_t program_counter) {
  for (size_t i = 0; i < g_runtime_debug_function_count; i++) {
    const MettleCrashFunctionInfo *info = &g_runtime_debug_functions[i];
    uintptr_t start = (uintptr_t)info->start_address;
    uintptr_t end = (uintptr_t)info->end_address;
    if (program_counter >= start && program_counter < end) {
      return info;
    }
  }
  for (size_t t = g_runtime_extra_code_count; t-- > 0;) {
    const MettleCrashExtraCode *extra = &g_runtime_extra_code[t];
    for (size_t i = 0; i < extra->function_count; i++) {
      const MettleCrashFunctionInfo *info = &extra->functions[i];
      if (program_counter >= (uintptr_t)info->start_address &&
          program_counter < (uintptr_t)info->end_address) {
        return info;
      }
    }
  }
  return NULL;
}

static const MettleCrashLocationInfo *
mettle_crash_find_extra_location(uintptr_t program_counter,
                                 const MettleCrashFunctionInfo *function_info) {
  for (size_t t = 0; t < g_runtime_extra_code_count; t++) {
    const MettleCrashExtraCode *extra = &g_runtime_extra_code[t];
    const MettleCrashLocationInfo *best = NULL;
    if (function_info < extra->functions ||
        function_info >= extra->functions + extra->function_count) {
      continue;
    }
    for (size_t i = 0; i < extra->location_count; i++) {
      const MettleCrashLocationInfo *info = &extra->locations[i];
      uintptr_t address = (uintptr_t)info->address;
      if (address < (uintptr_t)function_info->start_address ||
          address >= (uintptr_t)function_info->end_address ||
          address > program_counter) {
        continue;
      }
      if (!best || address >= (uintptr_t)best->address) {
        best = info;
      }
    }
    return best;
  }
  return NULL;
}

static int64_t (*g_live_resume_point)(int64_t stack) = NULL;
static int64_t (*g_live_recover_wait)(int64_t slot) = NULL;
static void (*g_live_resume_jump)(int64_t slot) = NULL;

static int g_crash_quiet_recovery = 0;

void mettle_crash_set_quiet_recovery(int32_t on) { g_crash_quiet_recovery = on != 0; }

void mettle_crash_set_live_recovery(int64_t point, int64_t wait, int64_t jump) {
  g_live_resume_point = (int64_t (*)(int64_t))(uintptr_t)point;
  g_live_recover_wait = (int64_t (*)(int64_t))(uintptr_t)wait;
  g_live_resume_jump = (void (*)(int64_t))(uintptr_t)jump;
}

static int64_t *mettle_crash_live_resume_slot(uintptr_t stack) {
  int64_t slot;
  if (!g_live_resume_point || !g_live_recover_wait || !stack) {
    return NULL;
  }
  slot = g_live_resume_point((int64_t)stack);
  return slot ? (int64_t *)(uintptr_t)slot : NULL;
}

void mettle_crash_register_extra_code(const MettleCrashFunctionInfo *functions,
                                      size_t function_count,
                                      const MettleCrashLocationInfo *locations,
                                      size_t location_count) {
  size_t slot = g_runtime_extra_code_count;
  if (!functions || function_count == 0 ||
      slot >= METTLE_CRASH_EXTRA_CODE_LIMIT) {
    return;
  }
  g_runtime_extra_code[slot].functions = functions;
  g_runtime_extra_code[slot].function_count = function_count;
  g_runtime_extra_code[slot].locations = locations;
  g_runtime_extra_code[slot].location_count = locations ? location_count : 0;
  g_runtime_extra_code_count = slot + 1u;
}

static const MettleCrashLocationInfo *
mettle_crash_nearest_location(uintptr_t program_counter,
                              const MettleCrashFunctionInfo *function_info) {
  const MettleCrashLocationInfo *locations = g_runtime_sorted_locations
                                                 ? g_runtime_sorted_locations
                                                 : g_runtime_debug_locations;
  size_t location_count = g_runtime_sorted_location_count
                              ? g_runtime_sorted_location_count
                              : g_runtime_debug_location_count;
  uintptr_t function_start =
      function_info ? (uintptr_t)function_info->start_address : 0;
  uintptr_t function_end =
      function_info ? (uintptr_t)function_info->end_address : UINTPTR_MAX;

  if (function_info && g_runtime_extra_code_count > 0 &&
      (function_info < g_runtime_debug_functions ||
       function_info >= g_runtime_debug_functions +
                            g_runtime_debug_function_count)) {
    return mettle_crash_find_extra_location(program_counter, function_info);
  }
  if (!locations || location_count == 0) {
    return NULL;
  }

  if (g_runtime_sorted_locations) {
    size_t low = 0;
    size_t high = location_count;
    const MettleCrashLocationInfo *best = NULL;

    while (low < high) {
      size_t mid = low + (high - low) / 2;
      uintptr_t address = (uintptr_t)locations[mid].address;
      if (address < function_start) {
        low = mid + 1;
        continue;
      }
      if (address >= function_end) {
        high = mid;
        continue;
      }
      if (address <= program_counter) {
        best = &locations[mid];
        low = mid + 1;
      } else {
        high = mid;
      }
    }
    return best;
  }

  const MettleCrashLocationInfo *best = NULL;
  uintptr_t best_address = 0;
  for (size_t i = 0; i < location_count; i++) {
    const MettleCrashLocationInfo *info = &locations[i];
    uintptr_t address = (uintptr_t)info->address;
    if (address < function_start || address >= function_end) {
      continue;
    }
    if (address <= program_counter && (!best || address >= best_address)) {
      best = info;
      best_address = address;
    }
  }
  return best;
}

static const MettleCrashLocationInfo *
mettle_crash_find_location(uintptr_t program_counter,
                           const MettleCrashFunctionInfo *function_info) {
  const MettleCrashLocationInfo *nearest =
      mettle_crash_nearest_location(program_counter, function_info);
  if (nearest && !function_info) {
    uintptr_t address = (uintptr_t)nearest->address;
    if (mettle_crash_find_function(address) ||
        mettle_crash_find_function(address - 1u)) {
      return NULL;
    }
  }
  return nearest;
}

static const MettleCrashTrapSiteInfo *
mettle_crash_find_trap_site(uintptr_t program_counter) {
  for (size_t i = 0; i < g_runtime_debug_trap_site_count; i++) {
    const MettleCrashTrapSiteInfo *site = &g_runtime_debug_trap_sites[i];
    if ((uintptr_t)site->address == program_counter) {
      return site;
    }
  }
  return NULL;
}

static void mettle_crash_write_caret_padding(uintptr_t column) {
  size_t spaces = column > 0 ? (size_t)(column - 1) : 0;
  for (size_t i = 0; i < spaces; i++) {
    mettle_crash_write_stderr(" ");
  }
}

static void mettle_crash_write_source_snippet(
    const MettleCrashTrapSiteInfo *site, uint64_t arg0, uint64_t arg1) {
  const char *source_line = site ? site->source_line : NULL;

  if (!site || !source_line || source_line[0] == '\0') {
    return;
  }

  mettle_crash_write_stderr("   |");
  mettle_crash_write_newline();
  mettle_crash_write_decimal_uintptr(site->line);
  mettle_crash_write_stderr(" | ");
  mettle_crash_write_stderr(source_line);
  mettle_crash_write_newline();
  mettle_crash_write_stderr("   | ");
  mettle_crash_write_caret_padding(site->column);
  mettle_crash_write_stderr("^");

  if (site->kind == METTLE_CRASH_TRAP_NULL_DEREF) {
    mettle_crash_write_stderr(" null pointer dereference");
  } else if (site->kind == METTLE_CRASH_TRAP_ARRAY_BOUNDS) {
    mettle_crash_write_stderr(" index ");
    mettle_crash_write_decimal_uint64(arg0);
    mettle_crash_write_stderr(" is out of bounds (0..");
    if (arg1 > 0) {
      mettle_crash_write_decimal_uint64(arg1 - 1u);
    } else {
      mettle_crash_write_stderr("0");
    }
    mettle_crash_write_stderr(")");
  }
  mettle_crash_write_newline();
}

static void mettle_crash_write_location_arrow(
    const char *function_name, const char *filename, uintptr_t line,
    uintptr_t column) {
  mettle_crash_write_stderr("  --> ");
  if (filename && filename[0] != '\0') {
    mettle_crash_write_stderr(filename);
    mettle_crash_write_stderr(":");
    mettle_crash_write_decimal_uintptr(line);
    mettle_crash_write_stderr(":");
    mettle_crash_write_decimal_uintptr(column);
  } else {
    mettle_crash_write_stderr("<unknown>");
  }
  if (function_name && function_name[0] != '\0') {
    mettle_crash_write_stderr(" in ");
    mettle_crash_write_stderr(function_name);
  }
  mettle_crash_write_newline();
}

static void mettle_crash_write_trap_headline(uint32_t kind, const char *message,
                                             uint64_t arg0, uint64_t arg1) {
  if (kind == METTLE_CRASH_TRAP_NULL_DEREF) {
    mettle_crash_write_stderr("Fatal error: null pointer dereference");
  } else if (kind == METTLE_CRASH_TRAP_ARRAY_BOUNDS) {
    mettle_crash_write_stderr("Fatal error: array index out of bounds (index ");
    mettle_crash_write_decimal_uint64(arg0);
    mettle_crash_write_stderr(", length ");
    mettle_crash_write_decimal_uint64(arg1);
    mettle_crash_write_stderr(")");
  } else if (kind == METTLE_CRASH_TRAP_PANIC) {
    mettle_crash_write_stderr("panic: ");
    if (message && arg0) {
      mettle_crash_write_stderr_bytes(message, (size_t)arg0);
    }
  } else if (message && message[0] != '\0') {
    mettle_crash_write_stderr(message);
  } else {
    mettle_crash_write_stderr("Fatal runtime trap");
  }
  mettle_crash_write_newline();
}

static void mettle_crash_write_trap_report(uintptr_t program_counter,
                                           uint32_t kind, const char *message,
                                           uint64_t arg0, uint64_t arg1) {
  const MettleCrashTrapSiteInfo *site =
      mettle_crash_find_trap_site(program_counter);
  const MettleCrashFunctionInfo *function_info =
      mettle_crash_find_function(program_counter);
  const MettleCrashLocationInfo *location_info =
      mettle_crash_find_location(program_counter, function_info);
  const char *function_name = NULL;
  const char *filename = NULL;
  uintptr_t line = 0;
  uintptr_t column = 0;

  mettle_crash_write_trap_headline(site ? site->kind : kind, message, arg0, arg1);

  if (site) {
    function_name = site->function_name;
    filename = site->filename;
    line = site->line;
    column = site->column;
  } else if (location_info) {
    function_name = location_info->function_name;
    filename = location_info->filename;
    line = location_info->line;
    column = location_info->column;
  } else if (function_info) {
    function_name = function_info->function_name;
    filename = function_info->filename;
    line = function_info->line;
    column = function_info->column;
  }

  if (filename && line > 0) {
    mettle_crash_write_location_arrow(function_name, filename, line, column);
    mettle_crash_write_source_snippet(site, arg0, arg1);
    return;
  }

  mettle_crash_write_stderr(
      "  no source location in this build; rebuild with -s for the file, line "
      "and stack trace");
  mettle_crash_write_newline();
}

static void mettle_crash_print_frame(size_t index, uintptr_t program_counter) {
  const MettleCrashFunctionInfo *function_info =
      mettle_crash_find_function(program_counter);
  const MettleCrashLocationInfo *location_info =
      mettle_crash_find_location(program_counter, function_info);
  const char *function_name = "<unknown>";
  const char *filename = NULL;
  uintptr_t line = 0;
  uintptr_t column = 0;

  if (location_info) {
    function_name =
        location_info->function_name ? location_info->function_name : function_name;
    filename = location_info->filename;
    line = location_info->line;
    column = location_info->column;
  } else if (function_info) {
    function_name =
        function_info->function_name ? function_info->function_name : function_name;
    filename = function_info->filename;
    line = function_info->line;
    column = function_info->column;
  }

  if (filename && line > 0) {
    mettle_crash_write_stderr("  #");
    mettle_crash_write_decimal_uintptr((uintptr_t)index);
    mettle_crash_write_stderr(" ");
    mettle_crash_write_stderr(function_name);
    mettle_crash_write_stderr(" at ");
    mettle_crash_write_stderr(filename);
    mettle_crash_write_stderr(":");
    mettle_crash_write_decimal_uintptr(line);
    mettle_crash_write_stderr(":");
    mettle_crash_write_decimal_uintptr(column);
    mettle_crash_write_stderr(" (");
    mettle_crash_write_pointer((void *)program_counter);
    mettle_crash_write_stderr(")");
    mettle_crash_write_newline();
  } else {
    mettle_crash_write_stderr("  #");
    mettle_crash_write_decimal_uintptr((uintptr_t)index);
    mettle_crash_write_stderr(" ");
    mettle_crash_write_stderr(function_name);
    mettle_crash_write_stderr(" (");
    mettle_crash_write_pointer((void *)program_counter);
    mettle_crash_write_stderr(")");
    mettle_crash_write_newline();
  }
}

static void mettle_crash_write_precision_hint(void) {
  if (g_runtime_debug_location_count > 0 ||
      g_runtime_debug_function_count == 0) {
    return;
  }
  mettle_crash_write_stderr(
      "Lines above are where each function is declared; rebuild with -s for "
      "the exact statement.");
  mettle_crash_write_newline();
}

static uintptr_t mettle_crash_jump_caller(uintptr_t return_address,
                                          uintptr_t stack_pointer,
                                          uintptr_t frame_pointer) {
  if (return_address == 0 || frame_pointer < stack_pointer ||
      !mettle_crash_address_is_readable((const void *)frame_pointer,
                                        sizeof(uintptr_t) * 2) ||
      !mettle_crash_address_is_readable((const void *)(return_address - 1u),
                                        1)) {
    return 0;
  }
  if (g_runtime_debug_function_count > 0 &&
      !mettle_crash_find_function(return_address - 1u)) {
    return 0;
  }
  return return_address - 1u;
}

static void mettle_crash_classify_jump(uintptr_t target, uintptr_t caller) {
  mettle_crash_write_stderr(caller
                                ? "This is a call through a "
                                : "The program jumped to this address: a call "
                                  "through a ");
  mettle_crash_write_stderr(target == 0 ? "null" : "bad");
  mettle_crash_write_stderr(
      caller ? " function pointer"
             : " function pointer, or an overwritten return address");
  mettle_crash_write_newline();
}

static void mettle_crash_print_trace_from_frame(uintptr_t program_counter,
                                                uintptr_t caller,
                                                uintptr_t frame_pointer) {
  mettle_crash_write_stderr("Stack trace:");
  mettle_crash_write_newline();
  mettle_crash_print_frame(0, program_counter);

  uintptr_t current_frame = frame_pointer;
  size_t index = 1;
  if (caller) {
    mettle_crash_print_frame(index++, caller);
  }
  while (index < 32) {
    uintptr_t next_frame = 0;
    uintptr_t return_address = 0;

    if (!current_frame ||
        !mettle_crash_address_is_readable((const void *)current_frame,
                                          sizeof(uintptr_t) * 2)) {
      break;
    }

    next_frame = *((uintptr_t *)current_frame);
    return_address = *(((uintptr_t *)current_frame) + 1);

    if (next_frame <= current_frame || return_address == 0) {
      break;
    }

    if (index == 1 && return_address == program_counter) {
      current_frame = next_frame;
      continue;
    }

#if defined(MT_HOSTED)
    if (g_runtime_debug_function_count > 0 &&
        !mettle_crash_find_function(return_address - 1u)) {
      break;
    }
#endif
    mettle_crash_print_frame(index, return_address - 1u);
    current_frame = next_frame;
    index++;
  }
  mettle_crash_write_precision_hint();
}

#if defined(_WIN32) || defined(_WIN64)
#ifndef DBG_PRINTEXCEPTION_C
#define DBG_PRINTEXCEPTION_C ((DWORD)0x40010006u)
#endif
#ifndef DBG_PRINTEXCEPTION_WIDE_C
#define DBG_PRINTEXCEPTION_WIDE_C ((DWORD)0x4001000Au)
#endif
#ifndef MS_VC_EXCEPTION
#define MS_VC_EXCEPTION ((DWORD)0x406D1388u)
#endif

static void mettle_crash_terminate_with_code(UINT exit_code) {
  HANDLE process = GetCurrentProcess();
  TerminateProcess(process, exit_code);
}

static int mettle_crash_win_try_resume(EXCEPTION_POINTERS *exception_info) {
  const EXCEPTION_RECORD *record = exception_info->ExceptionRecord;
  const CONTEXT *context = exception_info->ContextRecord;
  if (record->ExceptionCode != EXCEPTION_STACK_OVERFLOW && context) {
    int64_t *slot = mettle_crash_live_resume_slot((uintptr_t)context->Rsp);
    if (slot && g_live_recover_wait((int64_t)(uintptr_t)slot)) {
      CONTEXT *resume = exception_info->ContextRecord;
      resume->Rbx = (DWORD64)slot[0];
      resume->Rbp = (DWORD64)slot[1];
      resume->Rdi = (DWORD64)slot[2];
      resume->Rsi = (DWORD64)slot[3];
      resume->R12 = (DWORD64)slot[4];
      resume->R13 = (DWORD64)slot[5];
      resume->R14 = (DWORD64)slot[6];
      resume->R15 = (DWORD64)slot[7];
      resume->Rsp = (DWORD64)slot[8];
      resume->Rip = (DWORD64)slot[9];
      resume->Rax = 1;
      memcpy(&resume->Xmm6, &slot[16], 16u * 10u);
      return 1;
    }
  }
  return 0;
}

static int mettle_crash_win_is_bad_jump(const EXCEPTION_RECORD *record) {
  return record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
         record->NumberParameters >= 2 &&
         record->ExceptionInformation[0] == 8u &&
         record->ExceptionInformation[1] ==
             (ULONG_PTR)record->ExceptionAddress;
}

static uintptr_t mettle_crash_win_jump_caller(const EXCEPTION_RECORD *record,
                                              const CONTEXT *context) {
  if (!context || !mettle_crash_win_is_bad_jump(record) ||
      !mettle_crash_address_is_readable((const void *)context->Rsp,
                                        sizeof(uintptr_t))) {
    return 0;
  }
  return mettle_crash_jump_caller(*(const uintptr_t *)context->Rsp,
                                  (uintptr_t)context->Rsp,
                                  (uintptr_t)context->Rbp);
}

static void mettle_crash_win_write_access(const EXCEPTION_RECORD *record,
                                          uintptr_t caller) {
  const char *operation = "read";
  uintptr_t fault_address = (uintptr_t)record->ExceptionInformation[1];
  NT_TIB *tib = (NT_TIB *)NtCurrentTeb();

  if (record->ExceptionInformation[0] == 1u) {
    operation = "write";
  } else if (record->ExceptionInformation[0] == 8u) {
    operation = "execute";
  }
  mettle_crash_write_stderr("Attempted to ");
  mettle_crash_write_stderr(operation);
  mettle_crash_write_stderr(" inaccessible memory at ");
  mettle_crash_write_pointer((void *)fault_address);
  if (fault_address == 0) {
    mettle_crash_write_stderr(" (null pointer)");
  }
  mettle_crash_write_newline();
  if (mettle_crash_win_is_bad_jump(record)) {
    mettle_crash_classify_jump(fault_address, caller);
    return;
  }
  mettle_crash_classify_fault_address(fault_address,
                                      tib ? (uintptr_t)tib->StackLimit : 0,
                                      tib ? (uintptr_t)tib->StackBase : 0);
}

static void mettle_crash_write_fault_location(uintptr_t program_counter) {
  const MettleCrashFunctionInfo *function_info =
      mettle_crash_find_function(program_counter);
  const MettleCrashLocationInfo *location_info =
      mettle_crash_find_location(program_counter, function_info);
  if (location_info && location_info->filename && location_info->line > 0) {
    mettle_crash_write_location_arrow(
        location_info->function_name, location_info->filename,
        location_info->line, location_info->column);
  } else if (function_info && function_info->filename &&
             function_info->line > 0) {
    mettle_crash_write_location_arrow(
        function_info->function_name, function_info->filename,
        function_info->line, function_info->column);
  }
}

static LONG WINAPI
mettle_crash_unhandled_exception_filter(EXCEPTION_POINTERS *exception_info) {
  if (!exception_info || !exception_info->ExceptionRecord) {
    return EXCEPTION_CONTINUE_SEARCH;
  }

  {
    DWORD code = exception_info->ExceptionRecord->ExceptionCode;
    if (code == DBG_PRINTEXCEPTION_C || code == DBG_PRINTEXCEPTION_WIDE_C ||
        code == MS_VC_EXCEPTION) {
      return EXCEPTION_CONTINUE_EXECUTION;
    }
  }

  if (!mettle_crash_handler_enter()) {
    mettle_crash_terminate_with_code(1);
  }

  int tried_resume = 0;
  if (g_crash_quiet_recovery) {
    tried_resume = 1;
    if (mettle_crash_win_try_resume(exception_info)) {
      mettle_crash_handler_leave();
      return EXCEPTION_CONTINUE_EXECUTION;
    }
  }

  const EXCEPTION_RECORD *record = exception_info->ExceptionRecord;
  const CONTEXT *context = exception_info->ContextRecord;
  uintptr_t program_counter = (uintptr_t)record->ExceptionAddress;
  uintptr_t frame_pointer = context ? (uintptr_t)context->Rbp : 0;
  uintptr_t caller = mettle_crash_win_jump_caller(record, context);
  const MettleCrashTrapSiteInfo *trap_site =
      mettle_crash_find_trap_site(program_counter);

  mettle_crash_write_stderr("Unhandled runtime exception ");
  mettle_crash_write_hex_uintptr((uintptr_t)record->ExceptionCode, 8);
  mettle_crash_write_stderr(" (");
  mettle_crash_write_stderr(
      mettle_crash_exception_name(record->ExceptionCode));
  mettle_crash_write_stderr(")");
  mettle_crash_write_newline();

  if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
      record->NumberParameters >= 2) {
    mettle_crash_win_write_access(record, caller);
  } else {
    mettle_crash_write_stderr("Exception address: ");
    mettle_crash_write_pointer((void *)program_counter);
    mettle_crash_write_newline();
  }

  if (trap_site) {
    mettle_crash_write_location_arrow(trap_site->function_name,
                                      trap_site->filename, trap_site->line,
                                      trap_site->column);
    mettle_crash_write_source_snippet(trap_site, 0, 0);
  } else {
    mettle_crash_write_fault_location(caller ? caller : program_counter);
  }

  mettle_crash_print_trace_from_frame(program_counter, caller, frame_pointer);
  if (!tried_resume && mettle_crash_win_try_resume(exception_info)) {
    mettle_crash_handler_leave();
    return EXCEPTION_CONTINUE_EXECUTION;
  }
  mettle_crash_terminate_with_code(1);
  return EXCEPTION_EXECUTE_HANDLER;
}

static void mettle_crash_note_image_range(void) {
  const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
  if (!base) {
    return;
  }
  const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
    return;
  }
  const IMAGE_NT_HEADERS *nt =
      (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
  if (nt->Signature != IMAGE_NT_SIGNATURE) {
    return;
  }
  g_runtime_image_start = (uintptr_t)base;
  g_runtime_image_end = (uintptr_t)base + nt->OptionalHeader.SizeOfImage;
}

static int mettle_crash_address_is_live_code(uintptr_t address) {
  MEMORY_BASIC_INFORMATION info;
  if (address < g_runtime_image_end ||
      address - g_runtime_image_start >= 0x80000000u ||
      !VirtualQuery((LPCVOID)address, &info, sizeof(info))) {
    return 0;
  }
  return info.State == MEM_COMMIT && info.Type == MEM_PRIVATE &&
         (info.Protect & 0xFFu) == PAGE_EXECUTE_READ;
}

static LONG WINAPI
mettle_crash_vectored_exception_filter(EXCEPTION_POINTERS *exception_info) {
  if (!exception_info || !exception_info->ExceptionRecord) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  uintptr_t address =
      (uintptr_t)exception_info->ExceptionRecord->ExceptionAddress;
  const EXCEPTION_RECORD *record = exception_info->ExceptionRecord;
  int jumped_to_bad_address =
      record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
      record->NumberParameters >= 2 &&
      (uintptr_t)record->ExceptionInformation[1] == address;
  if (!jumped_to_bad_address && g_runtime_image_end != 0 &&
      (address < g_runtime_image_start || address >= g_runtime_image_end) &&
      !mettle_crash_address_is_live_code(address)) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  return mettle_crash_unhandled_exception_filter(exception_info);
}
#else

static void mettle_crash_terminate_with_code(int exit_code) {
  _exit(exit_code);
}

static void mettle_crash_extract_fault_context(void *ucontext_raw,
                                               uintptr_t *out_pc,
                                               uintptr_t *out_fp) {
  *out_pc = 0;
  *out_fp = 0;
#if defined(__linux__) && defined(__x86_64__)
  ucontext_t *uc = (ucontext_t *)ucontext_raw;
  if (uc) {
    *out_pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    *out_fp = (uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
  }
#elif defined(__APPLE__) && defined(__x86_64__)
  ucontext_t *uc = (ucontext_t *)ucontext_raw;
  if (uc && uc->uc_mcontext) {
    *out_pc = (uintptr_t)uc->uc_mcontext->__ss.__rip;
    *out_fp = (uintptr_t)uc->uc_mcontext->__ss.__rbp;
  }
#elif defined(__linux__) && defined(__aarch64__)
  ucontext_t *uc = (ucontext_t *)ucontext_raw;
  if (uc) {
    *out_pc = (uintptr_t)uc->uc_mcontext.pc;
    *out_fp = (uintptr_t)uc->uc_mcontext.regs[29];
  }
#elif defined(__APPLE__) && defined(__aarch64__)
  ucontext_t *uc = (ucontext_t *)ucontext_raw;
  if (uc && uc->uc_mcontext) {
#if defined(__darwin_arm_thread_state64_get_pc)
    *out_pc = (uintptr_t)__darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
    *out_fp = (uintptr_t)__darwin_arm_thread_state64_get_fp(uc->uc_mcontext->__ss);
#else
    *out_pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
    *out_fp = (uintptr_t)uc->uc_mcontext->__ss.__fp;
#endif
  }
#else
  (void)ucontext_raw;
#endif
}

#if defined(__linux__) && defined(__x86_64__)
static int mettle_crash_posix_try_resume(void *ucontext_raw) {
  if (ucontext_raw) {
    int64_t *slot = mettle_crash_live_resume_slot(
        (uintptr_t)((ucontext_t *)ucontext_raw)->uc_mcontext.gregs[REG_RSP]);
    if (slot && g_live_recover_wait((int64_t)(uintptr_t)slot)) {
      ucontext_t *uc = (ucontext_t *)ucontext_raw;
      uc->uc_mcontext.gregs[REG_RBX] = (greg_t)slot[0];
      uc->uc_mcontext.gregs[REG_RBP] = (greg_t)slot[1];
      uc->uc_mcontext.gregs[REG_R12] = (greg_t)slot[4];
      uc->uc_mcontext.gregs[REG_R13] = (greg_t)slot[5];
      uc->uc_mcontext.gregs[REG_R14] = (greg_t)slot[6];
      uc->uc_mcontext.gregs[REG_R15] = (greg_t)slot[7];
      uc->uc_mcontext.gregs[REG_RSP] = (greg_t)slot[8];
      uc->uc_mcontext.gregs[REG_RIP] = (greg_t)slot[9];
      uc->uc_mcontext.gregs[REG_RAX] = 1;
      return 1;
    }
  }
  return 0;
}
#elif defined(__linux__) && defined(__aarch64__)
static void mettle_crash_aarch64_restore_d8_d15(ucontext_t *uc,
                                                const int64_t *slot) {
  unsigned char *record = (unsigned char *)uc->uc_mcontext.__reserved;
  unsigned char *end = record + sizeof(uc->uc_mcontext.__reserved);
  while (record + 8 <= end) {
    uint32_t magic;
    uint32_t size;
    memcpy(&magic, record, 4);
    memcpy(&size, record + 4, 4);
    if (magic == 0u || size < 8u || record + size > end) {
      return;
    }
    if (magic == 0x46508001u && size >= 16u + 32u * 16u) {
      for (int i = 0; i < 8; i++) {
        memcpy(record + 16 + (size_t)(8 + i) * 16u, &slot[13 + i], 8);
      }
      return;
    }
    record += size;
  }
}

static int mettle_crash_posix_try_resume(void *ucontext_raw) {
  if (ucontext_raw) {
    ucontext_t *uc = (ucontext_t *)ucontext_raw;
    int64_t *slot = mettle_crash_live_resume_slot((uintptr_t)uc->uc_mcontext.sp);
    if (slot && g_live_recover_wait((int64_t)(uintptr_t)slot)) {
      for (int i = 0; i < 10; i++) {
        uc->uc_mcontext.regs[19 + i] = (uint64_t)slot[i];
      }
      uc->uc_mcontext.regs[29] = (uint64_t)slot[10];
      uc->uc_mcontext.sp = (uint64_t)slot[11];
      uc->uc_mcontext.pc = (uint64_t)slot[12];
      uc->uc_mcontext.regs[0] = 1u;
      mettle_crash_aarch64_restore_d8_d15(uc, slot);
      return 1;
    }
  }
  return 0;
}
#elif defined(__APPLE__) && defined(__aarch64__)
static int mettle_crash_posix_try_resume(void *ucontext_raw) {
  if (ucontext_raw && ((ucontext_t *)ucontext_raw)->uc_mcontext) {
    ucontext_t *uc = (ucontext_t *)ucontext_raw;
    uintptr_t sp = (uintptr_t)__darwin_arm_thread_state64_get_sp(uc->uc_mcontext->__ss);
    int64_t *slot = mettle_crash_live_resume_slot(sp);
    if (slot && g_live_recover_wait((int64_t)(uintptr_t)slot)) {
      for (int i = 0; i < 10; i++) {
        uc->uc_mcontext->__ss.__x[19 + i] = (uint64_t)slot[i];
      }
      __darwin_arm_thread_state64_set_fp(uc->uc_mcontext->__ss,
                                         (void *)(uintptr_t)slot[10]);
      __darwin_arm_thread_state64_set_sp(uc->uc_mcontext->__ss,
                                         (void *)(uintptr_t)slot[11]);
      __darwin_arm_thread_state64_set_pc_fptr(uc->uc_mcontext->__ss,
                                              (void *)(uintptr_t)slot[12]);
      uc->uc_mcontext->__ss.__x[0] = 1u;
      for (int i = 0; i < 8; i++) {
        memcpy(&uc->uc_mcontext->__ns.__v[8 + i], &slot[13 + i], 8);
      }
      return 1;
    }
  }
  return 0;
}
#elif defined(__APPLE__) && defined(__x86_64__)
static int mettle_crash_posix_try_resume(void *ucontext_raw) {
  if (ucontext_raw && ((ucontext_t *)ucontext_raw)->uc_mcontext) {
    ucontext_t *uc = (ucontext_t *)ucontext_raw;
    int64_t *slot = mettle_crash_live_resume_slot(
        (uintptr_t)uc->uc_mcontext->__ss.__rsp);
    if (slot && g_live_recover_wait((int64_t)(uintptr_t)slot)) {
      uc->uc_mcontext->__ss.__rbx = (uint64_t)slot[0];
      uc->uc_mcontext->__ss.__rbp = (uint64_t)slot[1];
      uc->uc_mcontext->__ss.__r12 = (uint64_t)slot[4];
      uc->uc_mcontext->__ss.__r13 = (uint64_t)slot[5];
      uc->uc_mcontext->__ss.__r14 = (uint64_t)slot[6];
      uc->uc_mcontext->__ss.__r15 = (uint64_t)slot[7];
      uc->uc_mcontext->__ss.__rsp = (uint64_t)slot[8];
      uc->uc_mcontext->__ss.__rip = (uint64_t)slot[9];
      uc->uc_mcontext->__ss.__rax = 1u;
      return 1;
    }
  }
  return 0;
}
#else
static int mettle_crash_posix_try_resume(void *ucontext_raw) {
  (void)ucontext_raw;
  return 0;
}
#endif

#if defined(__x86_64__)
static uintptr_t mettle_crash_stacked_return(uintptr_t stack_pointer) {
  return mettle_crash_address_is_readable((const void *)stack_pointer,
                                          sizeof(uintptr_t))
             ? *(const uintptr_t *)stack_pointer
             : 0;
}
#endif

static uintptr_t mettle_crash_posix_jump_caller(void *ucontext_raw,
                                                uintptr_t frame_pointer) {
  uintptr_t stack_pointer = 0;
  uintptr_t return_address = 0;
#if defined(__linux__) && defined(__x86_64__)
  ucontext_t *uc = (ucontext_t *)ucontext_raw;
  if (uc) {
    stack_pointer = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
    return_address = mettle_crash_stacked_return(stack_pointer);
  }
#elif defined(__APPLE__) && defined(__x86_64__)
  ucontext_t *uc = (ucontext_t *)ucontext_raw;
  if (uc && uc->uc_mcontext) {
    stack_pointer = (uintptr_t)uc->uc_mcontext->__ss.__rsp;
    return_address = mettle_crash_stacked_return(stack_pointer);
  }
#elif defined(__linux__) && defined(__aarch64__)
  ucontext_t *uc = (ucontext_t *)ucontext_raw;
  if (uc) {
    stack_pointer = (uintptr_t)uc->uc_mcontext.sp;
    return_address = (uintptr_t)uc->uc_mcontext.regs[30];
  }
#elif defined(__APPLE__) && defined(__aarch64__)
  ucontext_t *uc = (ucontext_t *)ucontext_raw;
  if (uc && uc->uc_mcontext) {
#if defined(__darwin_arm_thread_state64_get_lr)
    stack_pointer =
        (uintptr_t)__darwin_arm_thread_state64_get_sp(uc->uc_mcontext->__ss);
    return_address =
        (uintptr_t)__darwin_arm_thread_state64_get_lr(uc->uc_mcontext->__ss);
#else
    stack_pointer = (uintptr_t)uc->uc_mcontext->__ss.__sp;
    return_address = (uintptr_t)uc->uc_mcontext->__ss.__lr;
#endif
  }
#else
  (void)ucontext_raw;
#endif
  return mettle_crash_jump_caller(return_address, stack_pointer, frame_pointer);
}

static void mettle_crash_posix_write_access(uintptr_t fault_address,
                                            int bad_jump, uintptr_t caller) {
  mettle_crash_write_stderr("Faulting address: ");
  mettle_crash_write_pointer((void *)fault_address);
  if (fault_address == 0) {
    mettle_crash_write_stderr(bad_jump ? "  (null pointer)"
                                       : "  (null pointer dereference)");
  }
  mettle_crash_write_stderr("\n");
  if (bad_jump) {
    mettle_crash_classify_jump(fault_address, caller);
  } else {
    mettle_crash_classify_fault_address(fault_address, 0, 0);
  }
}

static int mettle_crash_is_divide_trap(int signo, void *ucontext_raw) {
#if defined(__aarch64__)
  uintptr_t pc = 0;
  uintptr_t fp = 0;
  uint32_t word = 0;
  if (signo != SIGTRAP) {
    return 0;
  }
  mettle_crash_extract_fault_context(ucontext_raw, &pc, &fp);
  if (!pc || !mettle_crash_address_is_readable((const void *)pc, 4)) {
    return 0;
  }
  memcpy(&word, (const void *)pc, 4);
  return word == (0xD4200000u | (METTLE_CRASH_BRK_DIVIDE_BY_ZERO << 5));
#else
  (void)signo;
  (void)ucontext_raw;
  return 0;
#endif
}

static void mettle_crash_crash_signal_handler(int signo, siginfo_t *info,
                                              void *ucontext_raw) {
  if (!mettle_crash_handler_enter()) {
    mettle_crash_terminate_with_code(128 + signo);
  }

  int tried_resume = 0;
  if (g_crash_quiet_recovery) {
    tried_resume = 1;
    if (mettle_crash_posix_try_resume(ucontext_raw)) {
      mettle_crash_handler_leave();
      return;
    }
  }

  mettle_crash_write_stderr("Unhandled runtime signal ");
  mettle_crash_write_decimal_uintptr((uintptr_t)signo);
  mettle_crash_write_stderr(" (");
  mettle_crash_write_stderr(mettle_crash_is_divide_trap(signo, ucontext_raw)
                                ? "arithmetic exception: integer divide by zero"
                                : mettle_crash_signal_name(signo));
  mettle_crash_write_stderr(")\n");

  uintptr_t program_counter = 0;
  uintptr_t frame_pointer = 0;
  uintptr_t caller = 0;
  mettle_crash_extract_fault_context(ucontext_raw, &program_counter,
                                     &frame_pointer);
  if (info && (signo == SIGSEGV || signo == SIGBUS)) {
    int bad_jump = frame_pointer != 0 &&
                   (uintptr_t)info->si_addr == program_counter;
    if (bad_jump) {
      caller = mettle_crash_posix_jump_caller(ucontext_raw, frame_pointer);
    }
    mettle_crash_posix_write_access((uintptr_t)info->si_addr, bad_jump, caller);
  }

  if (program_counter != 0 || caller != 0) {
    mettle_crash_write_stderr("Fault instruction: ");
    mettle_crash_write_pointer((void *)program_counter);
    mettle_crash_write_stderr("\n");
    mettle_crash_print_trace_from_frame(program_counter, caller, frame_pointer);
  } else {
    mettle_crash_write_stderr(
        "Stack trace unavailable (no machine context for this platform)\n");
  }

  if (!tried_resume && mettle_crash_posix_try_resume(ucontext_raw)) {
    mettle_crash_handler_leave();
    return;
  }

  mettle_crash_terminate_with_code(128 + signo);
}
#endif

void mettle_crash_register_image(const MettleCrashFunctionInfo *functions,
                                 size_t function_count,
                                 const MettleCrashLocationInfo *locations,
                                 size_t location_count) {
  MettleCrashDebugImage image = {0};
  static MettleCrashDebugHeader legacy_header;

  legacy_header.magic = METTLE_CRASH_DEBUG_MAGIC;
  legacy_header.version = METTLE_CRASH_DEBUG_VERSION;
  legacy_header.function_count = (uint32_t)function_count;
  legacy_header.location_count = (uint32_t)location_count;
  legacy_header.trap_site_count = 0;

  image.header = &legacy_header;
  image.functions = functions;
  image.locations = locations;
  image.trap_sites = NULL;
  mettle_crash_register_debug_image(&image);
}

void mettle_crash_register_debug_image(const MettleCrashDebugImage *image) {
  const MettleCrashDebugHeader *header = image ? image->header : NULL;
  size_t function_count = 0;
  size_t location_count = 0;
  size_t trap_site_count = 0;

  mettle_crash_release_sorted_locations();

  if (header && header->magic == METTLE_CRASH_DEBUG_MAGIC &&
      header->version == METTLE_CRASH_DEBUG_VERSION) {
    function_count = header->function_count;
    location_count = header->location_count;
    trap_site_count = header->trap_site_count;
  } else if (image) {
    function_count = image->functions ? 1 : 0;
    location_count = image->locations ? 1 : 0;
  }

  g_runtime_debug_header = header;
  g_runtime_debug_functions = image ? image->functions : NULL;
  g_runtime_debug_function_count = function_count;
  g_runtime_debug_locations = image ? image->locations : NULL;
  g_runtime_debug_location_count = location_count;
  g_runtime_debug_trap_sites = image ? image->trap_sites : NULL;
  g_runtime_debug_trap_site_count = trap_site_count;

  if (g_runtime_debug_locations && location_count > 0) {
    if (!mettle_crash_prepare_sorted_locations(g_runtime_debug_locations,
                                               location_count)) {
      g_runtime_debug_locations = image ? image->locations : NULL;
      g_runtime_sorted_locations = NULL;
      g_runtime_sorted_location_count = 0;
    }
  }
}

void mettle_crash_install(void) {
#if defined(_WIN32) || defined(_WIN64)
  if (InterlockedCompareExchange(&g_runtime_debug_handler_installed, 1, 0) == 0) {
    mettle_crash_note_image_range();
    g_runtime_debug_vectored_handler =
        AddVectoredExceptionHandler(1, mettle_crash_vectored_exception_filter);
    SetUnhandledExceptionFilter(mettle_crash_unhandled_exception_filter);
  }
#else
  if (g_runtime_debug_handler_installed) {
    return;
  }
  g_runtime_debug_handler_installed = 1;

  void (*handler)(int, void *, void *) =
      (void (*)(int, void *, void *))mettle_crash_crash_signal_handler;
  (void)mettle_install_signal_handler(SIGSEGV, handler);
  (void)mettle_install_signal_handler(SIGBUS, handler);
  (void)mettle_install_signal_handler(SIGFPE, handler);
  (void)mettle_install_signal_handler(SIGILL, handler);
  (void)mettle_install_signal_handler(SIGABRT, handler);
  (void)mettle_install_signal_handler(SIGTRAP, handler);
#endif
}

#if !defined(_WIN32) && !defined(_WIN64)
__attribute__((weak)) void mettle_crash_startup(void) { mettle_crash_install(); }
#endif

static void mettle_crash_trap_impl(uint32_t kind, const char *message,
                                   const void *program_counter,
                                   const void *frame_pointer, uint64_t arg0,
                                   uint64_t arg1) {
  if (!mettle_crash_handler_enter()) {
    mettle_crash_terminate_with_code(1);
    return;
  }

  int tried_resume = 0;
  if (g_crash_quiet_recovery && g_live_resume_jump) {
    tried_resume = 1;
    int64_t *quiet_slot =
        mettle_crash_live_resume_slot((uintptr_t)__builtin_frame_address(0));
    if (quiet_slot && g_live_recover_wait((int64_t)(uintptr_t)quiet_slot)) {
      mettle_crash_handler_leave();
      g_live_resume_jump((int64_t)(uintptr_t)quiet_slot);
    }
  }

  mettle_crash_write_trap_report((uintptr_t)program_counter, kind, message, arg0,
                                 arg1);
  if (program_counter || frame_pointer) {
    mettle_crash_print_trace_from_frame((uintptr_t)program_counter, 0,
                                        (uintptr_t)frame_pointer);
  }
  if (!tried_resume && g_live_resume_jump) {
    int64_t *slot =
        mettle_crash_live_resume_slot((uintptr_t)__builtin_frame_address(0));
    if (slot && g_live_recover_wait((int64_t)(uintptr_t)slot)) {
      mettle_crash_handler_leave();
      g_live_resume_jump((int64_t)(uintptr_t)slot);
    }
  }
  mettle_crash_terminate_with_code(1);
}

void mettle_crash_trap_ex(uint32_t kind, const char *message,
                          const void *program_counter,
                          const void *frame_pointer, uint64_t arg0,
                          uint64_t arg1) {
  mettle_crash_trap_impl(kind, message, program_counter, frame_pointer, arg0,
                         arg1);
}

__attribute__((noinline)) void mettle_crash_panic(const char *message,
                                                  uint64_t length) {
  void *const *frame = (void *const *)__builtin_frame_address(0);
  mettle_crash_trap_impl(
      METTLE_CRASH_TRAP_PANIC, message,
      (const char *)__builtin_return_address(0) - 1, frame ? frame[0] : NULL,
      length, 0);
}

__attribute__((noinline)) void mettle_crash_abort(const char *message) {
  void *const *frame = (void *const *)__builtin_frame_address(0);
  mettle_crash_trap_impl(METTLE_CRASH_TRAP_UNKNOWN, message,
                         (const char *)__builtin_return_address(0) - 1,
                         frame ? frame[0] : NULL, 0, 0);
}

void mettle_crash_trap(const char *message, const void *program_counter,
                      const void *frame_pointer) {
  mettle_crash_trap_impl(METTLE_CRASH_TRAP_UNKNOWN, message, program_counter,
                         frame_pointer, 0, 0);
}
