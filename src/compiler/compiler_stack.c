#include "compiler_stack.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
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
static void *stack_call_entry(void *context) {
  StackCall *call = (StackCall *)context;
  call->result = call->body(call->argc, call->argv);
  return NULL;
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
  pthread_attr_t attributes;
  pthread_t thread;
  if (pthread_attr_init(&attributes) == 0) {
    int ok = pthread_attr_setstacksize(&attributes, bytes) == 0 &&
             pthread_create(&thread, &attributes, stack_call_entry, &call) == 0;
    pthread_attr_destroy(&attributes);
    if (ok) {
      pthread_join(thread, NULL);
      return call.result;
    }
  }
#endif
  g_stack_bytes = METTLE_COMPILER_MAIN_STACK_BYTES;
  return body(argc, argv);
}
