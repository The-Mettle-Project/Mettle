#include "compiler_stack.h"

#ifdef _WIN32
#include <windows.h>
#else
long long mtlc_host_thread_create(void *attributes, unsigned long long stack,
                                  unsigned (*start)(void *), void *argument,
                                  unsigned flags, unsigned *thread_id);
unsigned mtlc_host_thread_wait(long long handle, unsigned milliseconds);
int mtlc_host_thread_close(long long handle);
#endif

typedef struct {
  MettleCompilerBody body;
  int argc;
  char **argv;
  int result;
} StackCall;

static size_t g_stack_bytes = METTLE_COMPILER_MAIN_STACK_BYTES;

size_t mettle_compiler_stack_bytes(void) { return g_stack_bytes; }

#ifdef _WIN32
static DWORD WINAPI stack_call_entry(LPVOID context) {
  StackCall *call = (StackCall *)context;
  call->result = call->body(call->argc, call->argv);
  return 0;
}
#else
static unsigned stack_call_entry(void *context) {
  StackCall *call = (StackCall *)context;
  call->result = call->body(call->argc, call->argv);
  return 0;
}
#endif

int mettle_compiler_run_on_stack(MettleCompilerBody body, int argc,
                                 char *argv[], size_t bytes) {
  StackCall call = {body, argc, argv, 0};
  g_stack_bytes = bytes;
#ifdef _WIN32
  HANDLE thread = CreateThread(NULL, bytes, stack_call_entry, &call,
                               STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
  if (thread) {
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    return call.result;
  }
#else
  unsigned id = 0;
  long long thread =
      mtlc_host_thread_create(NULL, bytes, stack_call_entry, &call, 0, &id);
  if (thread) {
    mtlc_host_thread_wait(thread, 0xffffffffu);
    mtlc_host_thread_close(thread);
    return call.result;
  }
#endif
  g_stack_bytes = METTLE_COMPILER_MAIN_STACK_BYTES;
  return body(argc, argv);
}
